// SPDX-License-Identifier: GPL-3.0-or-later

//! TwinPort, experimental: the frames the game renders from the second
//! player's camera.
//!
//! The co-op script host (ScriptHook VI's camera bridge) gives some game
//! ticks the second camera's pose, for the render side alone, and says so
//! through [`tick_view`] while the tick builds its frame. That tick's frame
//! is followed as [`crate::reflex`] follows a frame number, without NVAPI:
//! taken at the heap flip ([`frame_built`]), at the render thread's token
//! item ([`frame_posted`]), at the origin event ([`submit_begin`]), and at
//! the present ([`present_view`]). In split screen ([`set_layout`]) each
//! present copies its frame's centre band into its player's half of a
//! picture kept on the card ([`record_split`]), shown in the window: the
//! other half keeps the other view's last frame. With [`VIEWER`] a
//! second-view frame goes instead to a shared frame that another process
//! reads (`Local\TwinPortSecondView`, [`publish`]).

use std::cell::RefCell;
use std::collections::VecDeque;
use std::sync::Mutex;
use std::sync::OnceLock;
use std::sync::PoisonError;
use std::sync::atomic::{AtomicBool, AtomicU8, AtomicU64, Ordering, fence};

use windows::Win32::Graphics::Direct3D12::*;
use windows::Win32::Graphics::Dxgi::Common::{DXGI_FORMAT, DXGI_SAMPLE_DESC};

#[path = "coopview_frames.rs"]
mod frame_tags;

/// The first player's view: the window's.
pub const MAIN: u8 = 0;
/// The second player's view: the shared frame.
pub const SECOND: u8 = 1;
const NONE: u8 = u8::MAX;

/// Set the first time the script host names a tick's view.
static ACTIVE: AtomicBool = AtomicBool::new(false);
/// The view of the frame the update thread is building, for the next flip.
static PENDING: AtomicU8 = AtomicU8::new(NONE);
/// The latest flipped frame's view; a replacement or repeat token drops it, like Reflex.
static BUILT: Mutex<frame_tags::FrameTag> = Mutex::new(frame_tags::FrameTag::new());

/// As [`crate::reflex`]: one present is in flight, so more posted frames
/// than this are of items that never came to the origin event.
const POSTED: usize = 4;

struct Submitting {
    posted: VecDeque<(u8, bool)>,
    current: Option<u8>,
    tagged: bool,
}

static SUBMITTING: Mutex<Submitting> = Mutex::new(Submitting { posted: VecDeque::new(), current: None, tagged: false });

fn submitting() -> std::sync::MutexGuard<'static, Submitting> {
    SUBMITTING.lock().unwrap_or_else(PoisonError::into_inner)
}

/// How the second view is shown: [`VIEWER`] the shared frame (the first
/// prototype), [`TOP_BOTTOM`] or [`SIDE_BY_SIDE`] split screen (each half
/// the centre band of its view's frame), or [`SIDE_BY_SIDE_WHOLE`] and
/// [`TOP_BOTTOM_WHOLE`]: each view's frame whole, with its own projection,
/// in its half of a picture twice as wide or as tall (two 2560x1440 views
/// fill a 5120x1440 screen).
pub const VIEWER: u8 = 0;
pub const TOP_BOTTOM: u8 = 1;
pub const SIDE_BY_SIDE: u8 = 2;
pub const SIDE_BY_SIDE_WHOLE: u8 = 3;
pub const TOP_BOTTOM_WHOLE: u8 = 4;
static LAYOUT: AtomicU8 = AtomicU8::new(VIEWER);
/// Each view's DLSS history kept across the other view's frames, rather
/// than started again at each frame while the views alternate.
static KEEP_HISTORY: AtomicBool = AtomicBool::new(false);
/// The view of the frame the render thread is recording.
static RENDERING: AtomicU8 = AtomicU8::new(MAIN);
/// The view of the frame being presented, and presents since the last
/// second-view one (the split ends when the second player stops).
static SHOWING: AtomicU8 = AtomicU8::new(MAIN);
static SINCE_SECOND: AtomicU64 = AtomicU64::new(u64::MAX);
/// Presents without a second-view frame after which the window is whole again.
const SPLIT_LINGER: u64 = 30;

/// TwinPort Labs (R1): each view's state on the card kept apart. At each
/// frame of another view than the last one begun, the title textures the
/// host writes outside the alias pool are copied into twins of the view
/// that ends and the next view's twins copied back ([`plan_swap`]).
static SWAP: AtomicBool = AtomicBool::new(false);
/// The view of the last frame begun at the origin event.
static LAST_BEGUN: AtomicU8 = AtomicU8::new(MAIN);
/// A swap due ahead of the next title submission to the graphics queue:
/// `from << 4 | to`, or [`NONE`].
static SWAP_DUE: AtomicU8 = AtomicU8::new(NONE);

/// The script host's choice of layout, DLSS history and state swap; again
/// at each change.
pub fn set_layout(layout: u8, keep_history: bool, swap: bool) {
    let layout = if layout <= TOP_BOTTOM_WHOLE { layout } else { VIEWER };
    LAYOUT.store(layout, Ordering::Relaxed);
    KEEP_HISTORY.store(keep_history, Ordering::Relaxed);
    SWAP.store(swap, Ordering::Relaxed);
    if !swap {
        SWAP_DUE.store(NONE, Ordering::Relaxed);
    }
    tracing::info!(
        layout,
        keep_history,
        swap,
        "TwinPort second view: layout set (0 viewer, 1 top and bottom, 2 side by side, 3 and 4 the same with whole views)"
    );
}

/// The layout shows each view's frame whole.
pub(crate) fn whole(layout: u8) -> bool {
    matches!(layout, SIDE_BY_SIDE_WHOLE | TOP_BOTTOM_WHOLE)
}

/// The window's picture for a present of a `frame`-sized frame: twice as
/// wide or as tall when the split shows whole views, else the frame's size.
pub(crate) fn picture(split: Option<(u8, u8)>, [width, height]: [u32; 2]) -> [u32; 2] {
    match split {
        Some((_, SIDE_BY_SIDE_WHOLE)) => [width * 2, height],
        Some((_, TOP_BOTTOM_WHOLE)) => [width, height * 2],
        _ => [width, height],
    }
}

/// Whether the second view's frames are coming (the views alternate).
pub(crate) fn alternating() -> bool {
    ACTIVE.load(Ordering::Relaxed) && SINCE_SECOND.load(Ordering::Relaxed) <= SPLIT_LINGER
}

/// The views alternate and the second goes to the shared frame, not to the window.
pub(crate) fn viewer_alternating() -> bool {
    alternating() && LAYOUT.load(Ordering::Relaxed) == VIEWER
}

/// The present being recorded is split: its view and the layout.
pub(crate) fn split() -> Option<(u8, u8)> {
    let layout = LAYOUT.load(Ordering::Relaxed);
    (layout != VIEWER && alternating()).then(|| (SHOWING.load(Ordering::Relaxed), layout))
}

/// Whether VODKA's adaptive frame pacing (0.9.0) may hold the flips. Not while two views
/// alternate: it settles on the slower view's time, and our own sleep already spaces them.
/// `TWINPORT_SPLIT_PACING=1` keeps it, to compare.
pub(crate) fn paced() -> bool {
    static KEPT: OnceLock<bool> = OnceLock::new();
    !alternating() || *KEPT.get_or_init(|| std::env::var("TWINPORT_SPLIT_PACING").as_deref() == Ok("1"))
}

/// A second-view frame is presented in the shared frame, not the window.
pub(crate) fn diverted(view: u8) -> bool {
    view == SECOND && LAYOUT.load(Ordering::Relaxed) == VIEWER
}

/// The view whose DLSS history the render thread's frame uses.
pub(crate) fn rendering() -> u8 {
    RENDERING.load(Ordering::Relaxed)
}

/// DLSS starts its history again at each frame while the views alternate,
/// unless asked to keep one per view: the title's motion vectors go from
/// the frame before, which is the other camera's (hypothesis, to measure).
pub(crate) fn history_reset() -> bool {
    alternating() && !KEEP_HISTORY.load(Ordering::Relaxed)
}

/// TwinPort Labs: the title's upscaler resets per view, counted, and dropped
/// while the views alternate with a history each when `TWINPORT_IGNORE_TITLE_RESET=1`
/// (the title sees the other view's camera as a cut).
pub(crate) fn title_reset(second: bool, reset: bool) -> bool {
    static SEEN: [AtomicU64; 4] = [AtomicU64::new(0), AtomicU64::new(0), AtomicU64::new(0), AtomicU64::new(0)];
    static IGNORE: OnceLock<bool> = OnceLock::new();
    let v = usize::from(second);
    let n = SEEN[v].fetch_add(1, Ordering::Relaxed) + 1;
    let r = SEEN[2 + v].fetch_add(u64::from(reset), Ordering::Relaxed) + u64::from(reset);
    let ignore = *IGNORE.get_or_init(|| std::env::var("TWINPORT_IGNORE_TITLE_RESET").as_deref() == Ok("1"));
    let alternating = alternating() && KEEP_HISTORY.load(Ordering::Relaxed);
    if n % 300 == 0 {
        tracing::info!(view = v, dispatches = n, title_resets = r, alternating, ignore, "TwinPort views: upscaler resets asked by the title");
    }
    reset && !(ignore && alternating)
}

static DIVERTED: AtomicU64 = AtomicU64::new(0);
static SHOWN: AtomicU64 = AtomicU64::new(0);
static NOT_BEGUN: AtomicU64 = AtomicU64::new(0);
static NOT_RUN: AtomicU64 = AtomicU64::new(0);
static SHOWN_AGAIN: AtomicU64 = AtomicU64::new(0);
static UNPUBLISHED: AtomicU64 = AtomicU64::new(0);
/// Read backs sent ahead (`Host::read_view`): skipped with all three in the air,
/// dropped for a newer one that ran first, and the CPU time spent publishing.
pub(crate) static READ_SKIPPED: AtomicU64 = AtomicU64::new(0);
pub(crate) static READ_DROPPED: AtomicU64 = AtomicU64::new(0);
pub(crate) static PUBLISH_US: AtomicU64 = AtomicU64::new(0);
pub(crate) static PUBLISHED: AtomicU64 = AtomicU64::new(0);

/// The update thread builds a frame from view `view` ([`MAIN`] or
/// [`SECOND`]); called by the script host inside the tick, before the frame
/// is flipped.
pub fn tick_view(view: u8) {
    ACTIVE.store(true, Ordering::Relaxed);
    PENDING.store(if view == SECOND { SECOND } else { MAIN }, Ordering::Relaxed);
}

/// The update thread flips the frame heaps. Only the first flip after a
/// named view takes it.
pub fn frame_built() {
    if !ACTIVE.load(Ordering::Relaxed) {
        return;
    }
    let view = PENDING.swap(NONE, Ordering::Relaxed);
    if view == NONE {
        return;
    }
    if BUILT.lock().unwrap_or_else(PoisonError::into_inner).built(view) {
        NOT_BEGUN.fetch_add(1, Ordering::Relaxed);
    }
}

/// The render thread posts a frame's token item (`token` 0: a new frame,
/// whose item the submit thread runs as the origin event).
pub fn frame_posted(token: u64) {
    if !ACTIVE.load(Ordering::Relaxed) {
        return;
    }
    let (view, tagged) = BUILT
        .lock()
        .unwrap_or_else(PoisonError::into_inner)
        .posted(token, MAIN);
    if token != 0 {
        // A record shown again has no newly built frame to consume.
        RENDERING.store(MAIN, Ordering::Relaxed);
        SHOWN_AGAIN.fetch_add(1, Ordering::Relaxed);
        return;
    }
    RENDERING.store(view, Ordering::Relaxed);
    let mut submitting = submitting();
    submitting.posted.push_back((view, tagged));
    while submitting.posted.len() > POSTED {
        submitting.posted.pop_front();
        for entry in &mut submitting.posted {
            entry.1 = false;
        }
        NOT_RUN.fetch_add(1, Ordering::Relaxed);
    }
}

/// The submit thread begins a frame at the origin event.
pub(crate) fn submit_begin() {
    if !ACTIVE.load(Ordering::Relaxed) {
        return;
    }
    let mut submitting = submitting();
    let (view, tagged) = submitting.posted.pop_front().unwrap_or((MAIN, false));
    submitting.current = Some(view);
    submitting.tagged = tagged;
    let last = LAST_BEGUN.swap(view, Ordering::Relaxed);
    if last != view && SWAP.load(Ordering::Relaxed) {
        SWAP_DUE.store(last << 4 | view, Ordering::Relaxed);
    }
}

/// The view of the submission under way, when the plugin named it and the screen is split.
pub(crate) fn lux_origin() -> Option<usize> {
    if !SWAP.load(Ordering::Relaxed) || split().is_none() {
        return None;
    }
    let origin = submitting();
    origin.current.filter(|_| origin.tagged).map(usize::from)
}

/// The swap due ahead of this submission, if one is: the view that ends
/// and the one that begins.
pub(crate) fn swap_due() -> Option<(u8, u8)> {
    let due = SWAP_DUE.swap(NONE, Ordering::Relaxed);
    (due != NONE).then_some((due >> 4, due & 0xF))
}

/// A title texture's twins, one per view, and which hold that view's state.
struct Twin {
    host: std::sync::Weak<crate::resource::HostTexture>,
    views: [Option<ID3D12Resource>; 2],
    held: [bool; 2],
    bytes: u64,
}

struct Twins {
    by_host: std::collections::HashMap<usize, Twin>,
    bytes: u64,
    swaps: u64,
    refused: u64,
    /// Textures already described in the log ([`plan_swap`]).
    logged: std::collections::HashSet<usize>,
    /// Per routed texture ([`route_pairs`]): consecutive frames of each view
    /// that wrote it, and that did not.
    wrote: std::collections::HashMap<usize, [[u32; 2]; 2]>,
    routed: u64,
}

/// Compute submissions made while a swap was due: they ran on the view that
/// ended, or raced its copies (the swap goes ahead of the first graphics one).
static COMPUTE_AHEAD: AtomicU64 = AtomicU64::new(0);

/// The submit thread sends title lists to the compute queue.
pub(crate) fn compute_submitted() {
    if SWAP_DUE.load(Ordering::Relaxed) != NONE {
        COMPUTE_AHEAD.fetch_add(1, Ordering::Relaxed);
    }
}

/// Textures twinned beyond the screen-shaped ones (`TWINPORT_SWAP_EXTRA`:
/// `WxHfN` outside the alias pool, `WxHfN*` in it too, comma separated).
fn swap_extra() -> &'static [(u64, u32, i32, bool)] {
    static EXTRA: OnceLock<Vec<(u64, u32, i32, bool)>> = OnceLock::new();
    EXTRA.get_or_init(|| {
        // Default: the exposure pair (1x1 f2) and its downsample pair (2x2 f2), routed
        // per view ([`route_shape`]); an empty value twins none.
        let list: Vec<_> = std::env::var("TWINPORT_SWAP_EXTRA")
            .unwrap_or_else(|_| DEFAULT_ROUTED.to_owned())
            .split(',')
            .filter_map(|e| {
                let e = e.trim();
                let (e, pooled) = e.strip_suffix('*').map_or((e, false), |e| (e, true));
                let (w, rest) = e.split_once('x')?;
                let (h, f) = rest.split_once('f')?;
                Some((w.parse().ok()?, h.parse().ok()?, f.parse().ok()?, pooled))
            })
            .collect();
        tracing::info!(?list, "TwinPort views: extra textures twinned (TWINPORT_SWAP_EXTRA)");
        list
    })
}

/// Whether `TWINPORT_SWAP_EXTRA` names this texture.
fn extra_kept(desc: &D3D12_RESOURCE_DESC, pooled: bool) -> bool {
    swap_extra().iter().any(|&(w, h, f, any_pool)| {
        desc.Width == w && desc.Height == h && desc.Format.0 == f && (any_pool || !pooled)
    })
}

static TWINS: Mutex<Option<Twins>> = Mutex::new(None);

/// The card memory the twins may take (`TWINPORT_SWAP_BUDGET_MB`, 4096).
fn swap_budget() -> u64 {
    static BUDGET: OnceLock<u64> = OnceLock::new();
    *BUDGET.get_or_init(|| {
        std::env::var("TWINPORT_SWAP_BUDGET_MB").ok().and_then(|v| v.trim().parse().ok()).unwrap_or(4096) << 20
    })
}

/// One swap's copies: each live texture into its twin of the view that
/// ends, then the twins of the view that begins into the live textures
/// (only those that hold that view's state), and twins to let go once the
/// submission has run.
pub(crate) struct Swap {
    pub(crate) saves: Vec<(std::sync::Arc<crate::resource::HostTexture>, ID3D12Resource)>,
    pub(crate) restores: Vec<(std::sync::Arc<crate::resource::HostTexture>, ID3D12Resource)>,
    pub(crate) gone: Vec<ID3D12Resource>,
}

/// The copies of a swap from view `from` to view `to`; twins made as
/// needed, within [`swap_budget`].
pub(crate) fn plan_swap(host: &crate::host::Host, from: u8, to: u8) -> Swap {
    let (from, to) = (usize::from(from == SECOND), usize::from(to == SECOND));
    let live = crate::resource::written_all();
    let mut guard = TWINS.lock().unwrap_or_else(PoisonError::into_inner);
    let twins = guard.get_or_insert_with(|| Twins {
        by_host: Default::default(),
        bytes: 0,
        swaps: 0,
        refused: 0,
        logged: Default::default(),
        wrote: Default::default(),
        routed: 0,
    });
    let mut swap = Swap { saves: Vec::new(), restores: Vec::new(), gone: Vec::new() };
    let mut seen = std::collections::HashSet::with_capacity(live.len());
    let first = twins.swaps == 0;
    let mut shapes: std::collections::BTreeMap<(bool, u64, u32, i32), u32> = Default::default();
    // Routed shapes: (shape, key, title object, locked to view 0, to view 1).
    let mut routed: Vec<((u64, u32, i32), usize, usize, bool, bool)> = Vec::new();
    for (this, pooled, texture) in live {
        // SAFETY: a plain query on a live resource.
        let desc = unsafe { texture.texture.GetDesc() };
        let kept = (screen_shaped(&desc) && !pooled) || extra_kept(&desc, pooled);
        if twins.swaps < 1200 && twins.logged.insert(this) {
            tracing::info!(
                swaps = twins.swaps,
                resource = format_args!("{this:#x}"),
                shape = format_args!("{}x{} f{} d{} m{}", desc.Width, desc.Height, desc.Format.0, desc.DepthOrArraySize, desc.MipLevels),
                pooled,
                kept,
                "TwinPort views: written texture"
            );
        }
        if pooled && !kept {
            continue;
        }
        if first {
            *shapes.entry((kept, desc.Width, desc.Height, desc.Format.0)).or_default() += 1;
        }
        if !kept {
            continue;
        }
        let key = std::sync::Arc::as_ptr(&texture) as usize;
        if !pooled && route_shape(&desc) {
            // Written since the last swap: by the view that ends.
            let wrote = texture.take_swap_write();
            let w = twins.wrote.entry(key).or_default();
            w[from][usize::from(!wrote)] = w[from][usize::from(!wrote)].saturating_add(1);
            w[from][usize::from(wrote)] = 0;
            let locked = |v: usize| w[v][0] >= ROUTE_STREAK && w[1 - v][1] >= ROUTE_STREAK;
            routed.push(((desc.Width, desc.Height, desc.Format.0), key, this, locked(0), locked(1)));
        }
        seen.insert(key);
        if let Some(t) = twins.by_host.get(&key)
            && !t.host.upgrade().is_some_and(|h| std::sync::Arc::ptr_eq(&h, &texture))
        {
            let t = twins.by_host.remove(&key).expect("present");
            twins.bytes -= t.bytes;
            swap.gone.extend(t.views.into_iter().flatten());
        }
        if !twins.by_host.contains_key(&key) {
            twins.by_host.insert(
                key,
                Twin { host: std::sync::Arc::downgrade(&texture), views: [None, None], held: [false; 2], bytes: 0 },
            );
        }
        let twin = twins.by_host.get_mut(&key).expect("inserted");
        if twin.views[from].is_none() {
            let bytes = texture.host_bytes();
            if twins.bytes + bytes > swap_budget() {
                twins.refused += 1;
                continue;
            }
            let Some(made) = make_twin(host, &texture.texture) else {
                twins.refused += 1;
                continue;
            };
            twins.bytes += bytes;
            twin.bytes += bytes;
            twin.views[from] = Some(made);
        }
        swap.saves.push((texture.clone(), twin.views[from].clone().expect("made")));
        twin.held[from] = true;
        if twin.held[to]
            && let Some(back) = &twin.views[to]
        {
            swap.restores.push((texture, back.clone()));
        }
    }
    // A ping-pong pair under A/B cadence: the title writes one member on
    // view 0's frames, the other on view 1's, and reads the other member as
    // the previous result. Each view's previous result goes to the member it
    // reads: the restores of the two members are exchanged.
    let mut shapes_routed: Vec<(u64, u32, i32)> = routed.iter().map(|r| r.0).collect();
    shapes_routed.sort_unstable();
    shapes_routed.dedup();
    for shape in shapes_routed {
        let of: Vec<_> = routed.iter().filter(|r| r.0 == shape).collect();
        let (zero, one): (Vec<_>, Vec<_>) = (of.iter().filter(|r| r.3).collect(), of.iter().filter(|r| r.4).collect());
        let ([a], [b]) = (zero.as_slice(), one.as_slice()) else { continue };
        let at = |key: usize| swap.restores.iter().position(|(live, _)| std::sync::Arc::as_ptr(live) as usize == key);
        if let (Some(l), Some(r)) = (at(a.1), at(b.1)) {
            let left = swap.restores[l].1.clone();
            swap.restores[l].1 = swap.restores[r].1.clone();
            swap.restores[r].1 = left;
            twins.routed += 1;
            if twins.routed.is_power_of_two() {
                tracing::info!(
                    from, to, routes = twins.routed,
                    shape = format_args!("{}x{} f{}", shape.0, shape.1, shape.2),
                    view0 = format_args!("{:#x}", a.2), view1 = format_args!("{:#x}", b.2),
                    "TwinPort views: ping-pong history routed to each view (TWINPORT_ROUTE_PAIRS)"
                );
            }
        }
    }
    twins.wrote.retain(|key, _| seen.contains(key));
    let dead: Vec<usize> = twins.by_host.keys().copied().filter(|k| !seen.contains(k)).collect();
    for key in dead {
        let t = twins.by_host.remove(&key).expect("present");
        twins.bytes -= t.bytes;
        swap.gone.extend(t.views.into_iter().flatten());
    }
    if first {
        for kept in [true, false] {
            let list: Vec<String> = shapes
                .iter()
                .filter(|((k, ..), _)| *k == kept)
                .map(|((_, w, h, f), n)| format!("{w}x{h} f{f} x{n}"))
                .collect();
            tracing::info!(kept, shapes = list.join(", "), "TwinPort views: state swap (R1b) texture shapes");
        }
    }
    twins.swaps += 1;
    if twins.swaps.is_power_of_two() || twins.swaps % 600 == 0 {
        tracing::info!(
            swaps = twins.swaps,
            textures = twins.by_host.len(),
            saves = swap.saves.len(),
            restores = swap.restores.len(),
            twins_mb = twins.bytes >> 20,
            refused = twins.refused,
            compute_ahead = COMPUTE_AHEAD.load(Ordering::Relaxed),
            "TwinPort views: state swap (R1b), each view's screen-shaped textures kept apart"
        );
    }
    swap
}

/// The ping-pong pairs routed by default: the auto exposure (`PS_CalculateExposure`,
/// 1x1 f2) and the colour downsample it reads (`ColorDownsampleCS`, 2x2 f2). Shared,
/// they gave both views one exposure: one player turning darkened the other's picture.
const DEFAULT_ROUTED: &str = "1x1f2,2x2f2";

/// Frames of each view in a row a member must show its pattern before routing.
const ROUTE_STREAK: u32 = 4;

/// Shapes whose ping-pong pairs are routed per view (`TWINPORT_ROUTE_PAIRS`,
/// `WxHfN` comma separated; they must be twinned too, `TWINPORT_SWAP_EXTRA`
/// for any not screen-shaped).
fn route_shape(desc: &D3D12_RESOURCE_DESC) -> bool {
    static LIST: OnceLock<Vec<(u64, u32, i32)>> = OnceLock::new();
    LIST.get_or_init(|| {
        let list: Vec<_> = std::env::var("TWINPORT_ROUTE_PAIRS")
            .unwrap_or_else(|_| DEFAULT_ROUTED.to_owned())
            .split(',')
            .filter_map(|e| {
                let (w, rest) = e.trim().split_once('x')?;
                let (h, f) = rest.split_once('f')?;
                Some((w.parse().ok()?, h.parse().ok()?, f.parse().ok()?))
            })
            .collect();
        tracing::info!(?list, "TwinPort views: ping-pong pairs routed per view (TWINPORT_ROUTE_PAIRS)");
        list
    })
    .iter()
    .any(|&(w, h, f)| desc.Width == w && desc.Height == h && desc.Format.0 == f && desc.DepthOrArraySize == 1)
}

/// The title's last presented frame, `width << 32 | height`: the shape of its screen textures.
static FRAME: AtomicU64 = AtomicU64::new((16 << 32) | 9);

/// The title presents a frame of this size.
pub(crate) fn frame_presented([width, height]: [u32; 2]) {
    FRAME.store((u64::from(width) << 32) | u64::from(height), Ordering::Relaxed);
}

/// Whether a written texture is shaped like the title's frame (one 2D
/// picture of its aspect, from 256 wide): a view's history (colour, depth,
/// motion, the upscaler's), not a world cache (shadows, clipmaps,
/// wetness), which both views must share.
fn screen_shaped(desc: &D3D12_RESOURCE_DESC) -> bool {
    let frame = FRAME.load(Ordering::Relaxed);
    desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D
        && desc.DepthOrArraySize == 1
        && shaped_as([frame >> 32, frame & 0xFFFF_FFFF], [desc.Width, u64::from(desc.Height)])
}

/// From 256 wide, of the frame's aspect within 5%.
fn shaped_as([fw, fh]: [u64; 2], [w, h]: [u64; 2]) -> bool {
    w >= 256 && (w * fh).abs_diff(h * fw) <= w * fh / 20
}

/// The twins, all of them, once the swap is off: to retire.
pub(crate) fn twins_released() -> Vec<ID3D12Resource> {
    if SWAP.load(Ordering::Relaxed) {
        return Vec::new();
    }
    let Some(twins) = TWINS.lock().unwrap_or_else(PoisonError::into_inner).take() else {
        return Vec::new();
    };
    tracing::info!(twins_mb = twins.bytes >> 20, "TwinPort views: state swap off, twins released");
    twins.by_host.into_values().flat_map(|t| t.views.into_iter().flatten()).collect()
}

/// The time the submit thread took to plan and record a swap, summed up in
/// the log every 600 swaps.
pub(crate) fn swap_recorded(took: std::time::Duration) {
    static SUM: Mutex<(u32, f32, f32)> = Mutex::new((0, 0.0, 0.0));
    let ms = took.as_secs_f32() * 1000.0;
    let mut sum = SUM.lock().unwrap_or_else(PoisonError::into_inner);
    sum.0 += 1;
    sum.1 += ms;
    sum.2 = sum.2.max(ms);
    if sum.0 == 600 {
        tracing::info!(avg_ms = sum.1 / 600.0, max_ms = sum.2, "TwinPort views: state swap recorded on the submit thread, last 600");
        *sum = (0, 0.0, 0.0);
    }
}

/// A texture of the same description as `live`, in the common layout.
fn make_twin(host: &crate::host::Host, live: &ID3D12Resource) -> Option<ID3D12Resource> {
    // SAFETY: a plain query on a live resource.
    let desc = unsafe { live.GetDesc() };
    let heap = D3D12_HEAP_PROPERTIES { Type: D3D12_HEAP_TYPE_DEFAULT, ..Default::default() };
    let mut made: Option<ID3D12Resource> = None;
    // SAFETY: plain creation, the description of a live texture.
    unsafe {
        host.device
            .CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, None, &mut made)
            .ok()?;
    }
    let made = made?;
    crate::hostmem::committed(crate::hostmem::Pool::Diagnostics, &heap, &made);
    Some(made)
}

/// The title presents: the view of the frame its submission ends.
pub(crate) fn present_view() -> u8 {
    if !ACTIVE.load(Ordering::Relaxed) {
        return MAIN;
    }
    let view = submitting().current.take().unwrap_or(MAIN);
    SHOWING.store(view, Ordering::Relaxed);
    if view == SECOND {
        SINCE_SECOND.store(0, Ordering::Relaxed);
    } else {
        let _ = SINCE_SECOND.fetch_update(Ordering::Relaxed, Ordering::Relaxed, |n| Some(n.saturating_add(1)));
    }
    timings().frame(view, std::time::Instant::now());
    let count = if view == SECOND { &DIVERTED } else { &SHOWN }.fetch_add(1, Ordering::Relaxed) + 1;
    if view == SECOND && count.is_power_of_two() && count >= 64 {
        tracing::info!(
            second = count,
            main = SHOWN.load(Ordering::Relaxed),
            not_begun = NOT_BEGUN.load(Ordering::Relaxed),
            not_run = NOT_RUN.load(Ordering::Relaxed),
            shown_again = SHOWN_AGAIN.load(Ordering::Relaxed),
            unpublished = UNPUBLISHED.load(Ordering::Relaxed),
            read_skipped = READ_SKIPPED.load(Ordering::Relaxed),
            read_dropped = READ_DROPPED.load(Ordering::Relaxed),
            published = PUBLISHED.load(Ordering::Relaxed),
            publish_ms = PUBLISH_US.load(Ordering::Relaxed) as f64 / 1000.0 / PUBLISHED.load(Ordering::Relaxed).max(1) as f64,
            "TwinPort second view: frames so far"
        );
    }
    view
}

/// Each view's present intervals, summed up in the log every few seconds.
struct Timings {
    last: [Option<std::time::Instant>; 2],
    intervals: [Vec<f32>; 2],
    since: Option<std::time::Instant>,
}

static TIMINGS: Mutex<Timings> =
    Mutex::new(Timings { last: [None, None], intervals: [Vec::new(), Vec::new()], since: None });

fn timings() -> std::sync::MutexGuard<'static, Timings> {
    TIMINGS.lock().unwrap_or_else(PoisonError::into_inner)
}

impl Timings {
    fn frame(&mut self, view: u8, now: std::time::Instant) {
        let v = usize::from(view == SECOND);
        if let Some(last) = self.last[v].replace(now) {
            self.intervals[v].push(now.duration_since(last).as_secs_f32() * 1000.0);
        }
        let since = *self.since.get_or_insert(now);
        if now.duration_since(since).as_secs() < 5 {
            return;
        }
        self.since = Some(now);
        let [main, second] = std::mem::take(&mut self.intervals).map(|mut i| summary(&mut i));
        if second.is_none() {
            return;
        }
        let show = |s: Option<Summary>| s.map_or_else(|| "none".to_owned(), |s| format!("{:.1} fps, {:.1} ms avg, {:.1} ms p99, {:.1} fps 1% low", s.fps, s.avg_ms, s.p99_ms, s.low_fps));
        tracing::info!(first = %show(main), second = %show(second), layout = LAYOUT.load(Ordering::Relaxed), "TwinPort views: each player's frames, last 5 s");
    }
}

#[derive(Clone, Copy, Debug, PartialEq)]
struct Summary {
    fps: f32,
    avg_ms: f32,
    p99_ms: f32,
    /// The rate the slowest 1% of intervals would give.
    low_fps: f32,
}

/// Frame rate, mean, 99th percentile and 1% low of present intervals in ms.
fn summary(intervals: &mut [f32]) -> Option<Summary> {
    if intervals.is_empty() {
        return None;
    }
    intervals.sort_by(f32::total_cmp);
    let total: f32 = intervals.iter().sum();
    let avg_ms = total / intervals.len() as f32;
    let p99_ms = intervals[(intervals.len() * 99).div_ceil(100) - 1];
    let worst = &intervals[intervals.len() - intervals.len().div_ceil(100)..];
    let low_ms = worst.iter().sum::<f32>() / worst.len() as f32;
    Some(Summary { fps: 1000.0 / avg_ms, avg_ms, p99_ms, low_fps: 1000.0 / low_ms })
}

/// The centre band of a `width`×`height` frame of `view` that its half of
/// the split picture shows (the frame's aspect is kept), and the corner of
/// that half: the first player on top or on the left.
pub(crate) fn split_region(view: u8, layout: u8, width: u32, height: u32) -> (D3D12_BOX, [u32; 2]) {
    let second = view == SECOND;
    if whole(layout) {
        let all = D3D12_BOX { left: 0, top: 0, front: 0, right: width, bottom: height, back: 1 };
        let at = match (second, layout) {
            (false, _) => [0, 0],
            (true, SIDE_BY_SIDE_WHOLE) => [width, 0],
            (true, _) => [0, height],
        };
        return (all, at);
    }
    if layout == SIDE_BY_SIDE {
        let half = width / 2;
        let left = (width - half) / 2;
        (D3D12_BOX { left, top: 0, front: 0, right: left + half, bottom: height, back: 1 }, [if second { width - half } else { 0 }, 0])
    } else {
        let half = height / 2;
        let top = (height - half) / 2;
        (D3D12_BOX { left: 0, top, front: 0, right: width, bottom: top + half, back: 1 }, [0, if second { height - half } else { 0 }])
    }
}

/// In a split that crops ([`TOP_BOTTOM`], [`SIDE_BY_SIDE`]) the passes named in `coopview_band.txt`
/// (program hashes of the title) run over the band the split shows plus a guard, in internal
/// pixels. The projection, the jitter and every texture keep their size.
/// `TWINPORT_PARTIAL=<guard>` changes the guard, `0` turns it off; `TWINPORT_PARTIAL_PASSES=<file>`
/// reads another list; `TWINPORT_PARTIAL_SWITCH=<seconds>`: on and off by turns, to compare in one run.
struct Partial {
    guard: f32,
    programs: std::collections::HashSet<String>,
    switch: Option<(std::time::Instant, u64)>,
}

fn partial() -> Option<&'static Partial> {
    static PARTIAL: OnceLock<Option<Partial>> = OnceLock::new();
    PARTIAL
        .get_or_init(|| {
            let guard = std::env::var("TWINPORT_PARTIAL").ok().and_then(|g| g.parse().ok()).unwrap_or(64.0);
            if !(guard > 0.0) {
                return None;
            }
            let text = match std::env::var_os("TWINPORT_PARTIAL_PASSES") {
                Some(path) => std::fs::read_to_string(&path)
                    .inspect_err(|error| tracing::warn!(%error, "TwinPort partial: no pass list"))
                    .ok()?,
                None => include_str!("coopview_band.txt").to_owned(),
            };
            let programs: std::collections::HashSet<String> = text
                .lines()
                .filter_map(|l| l.split_whitespace().next())
                .filter(|w| w.len() == 16 && w.bytes().all(|b| b.is_ascii_hexdigit()))
                .map(str::to_owned)
                .collect();
            let switch = std::env::var("TWINPORT_PARTIAL_SWITCH").ok().and_then(|s| s.parse().ok()).filter(|s| *s > 0);
            tracing::info!(guard, programs = programs.len(), ?switch, "TwinPort partial: the visible band alone for these programs");
            Some(Partial { guard, programs, switch: switch.map(|s| (std::time::Instant::now(), s)) })
        })
        .as_ref()
}

/// Whether the program of this hash runs over the visible band alone.
pub(crate) fn partial_program(hash: &str) -> bool {
    partial().is_some_and(|p| p.programs.contains(hash))
}

/// [`partial_program`] by the program's container.
pub(crate) fn partial_container(container: &[u8]) -> bool {
    partial().is_some_and(|p| p.programs.contains(&blake3::hash(container).to_hex()[..16]))
}

/// The band being shown as fractions of a frame: left, top, right, bottom. None when the frame
/// is shown whole, or without an upscaler (its render size says what a guard pixel is).
fn band() -> Option<[f32; 4]> {
    let p = partial()?;
    let (_, layout) = split()?;
    if let Some((since, every)) = p.switch {
        static ON: AtomicBool = AtomicBool::new(false);
        let on = since.elapsed().as_secs() / every % 2 == 1;
        if ON.swap(on, Ordering::Relaxed) != on {
            tracing::info!(on, "TwinPort partial: switched");
        }
        if !on {
            return None;
        }
    }
    let [width, height, ..] = crate::dlss::dispatch_sizes()?;
    band_of(layout, [width, height], p.guard)
}

fn band_of(layout: u8, [width, height]: [u32; 2], guard: f32) -> Option<[f32; 4]> {
    let edge = |side: u32| (0.25 - guard / side as f32).max(0.0);
    match layout {
        TOP_BOTTOM => Some([0.0, edge(height), 1.0, 1.0 - edge(height)]),
        SIDE_BY_SIDE => Some([edge(width), 0.0, 1.0 - edge(width), 1.0]),
        _ => None,
    }
}

/// The band in a viewport that covers the render or the output size, or a half or a quarter of
/// one; none for any other (a shadow map, a screen in the world).
pub(crate) fn band_rect(width: u32, height: u32) -> Option<windows::Win32::Foundation::RECT> {
    let band = band()?;
    let [rw, rh, ow, oh] = crate::dlss::dispatch_sizes()?;
    let screen = [(rw, rh), (ow, oh)].into_iter().any(|(w, h)| (0..3).any(|k| (w >> k, h >> k) == (width, height)));
    screen.then(|| rect_of(band, width, height))
}

fn rect_of([left, top, right, bottom]: [f32; 4], width: u32, height: u32) -> windows::Win32::Foundation::RECT {
    let (w, h) = (width as f32, height as f32);
    windows::Win32::Foundation::RECT {
        left: (left * w).floor() as i32,
        top: (top * h).floor() as i32,
        right: (right * w).ceil() as i32,
        bottom: (bottom * h).ceil() as i32,
    }
}

/// `rect` inside `band` (empty when they do not meet).
pub(crate) fn held(
    rect: &windows::Win32::Foundation::RECT,
    band: &windows::Win32::Foundation::RECT,
) -> windows::Win32::Foundation::RECT {
    let (left, top) = (rect.left.max(band.left), rect.top.max(band.top));
    windows::Win32::Foundation::RECT {
        left,
        top,
        right: rect.right.min(band.right).max(left),
        bottom: rect.bottom.min(band.bottom).max(top),
    }
}

/// One part of the partial rendering, unless its own variable turns it off.
fn also(name: &'static str, asked: &OnceLock<bool>) -> bool {
    *asked.get_or_init(|| partial().is_some() && std::env::var(name).as_deref() != Ok("0"))
}

/// Whether the upscaler works on the band alone (not with `TWINPORT_PARTIAL_DLSS=0`).
pub(crate) fn partial_upscale() -> bool {
    static ASKED: OnceLock<bool> = OnceLock::new();
    also("TWINPORT_PARTIAL_DLSS", &ASKED)
}

/// The band of the upscaler's input and of its output, each as its first pixel and its size, in
/// the exact ratio of the whole pictures.
pub(crate) fn upscale_band(render: [u32; 2], output: [u32; 2]) -> Option<[[u32; 4]; 2]> {
    partial_upscale().then(band).flatten().and_then(|b| upscale_rects(b, render, output))
}

fn upscale_rects(band: [f32; 4], render: [u32; 2], output: [u32; 2]) -> Option<[[u32; 4]; 2]> {
    let (mut from, mut to) = ([0; 4], [0; 4]);
    for i in 0..2 {
        // Pixels of the input that fall on whole pixels of the output.
        let step = (1..=64).find(|s| render[i] % s == 0 && s * output[i] % render[i] == 0 && s % 8 == 0)?;
        let first = (band[i] * render[i] as f32) as u32 / step * step;
        let last = ((band[i + 2] * render[i] as f32).ceil() as u32).next_multiple_of(step).min(render[i]);
        (from[i], from[i + 2]) = (first, last - first);
        (to[i], to[i + 2]) = (first * output[i] / render[i], (last - first) * output[i] / render[i]);
    }
    Some([from, to])
}

/// The boxes of the band in each mip of a view's texture, for the swap to copy alone
/// (not with `TWINPORT_PARTIAL_SWAP=0`); none for a texture it must copy whole.
pub(crate) fn swap_boxes(texture: &ID3D12Resource) -> Option<Vec<D3D12_BOX>> {
    static ASKED: OnceLock<bool> = OnceLock::new();
    if !also("TWINPORT_PARTIAL_SWAP", &ASKED) {
        return None;
    }
    // SAFETY: a plain query on a live resource.
    let desc = unsafe { texture.GetDesc() };
    // A part of a depth buffer cannot be copied.
    if desc.Flags.0 & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL.0 != 0 || desc.SampleDesc.Count != 1 || desc.DepthOrArraySize != 1 {
        return None;
    }
    let (w, h) = (desc.Width as u32, desc.Height);
    band_rect(w, h)?;
    let band = band()?;
    let boxes = (0..u32::from(desc.MipLevels)).map(|mip| {
        let r = rect_of(band, (w >> mip).max(1), (h >> mip).max(1));
        D3D12_BOX { left: r.left as u32, top: r.top as u32, front: 0, right: r.right as u32, bottom: r.bottom as u32, back: 1 }
    });
    Some(boxes.collect())
}

/// The groups of a dispatch of `groups` over the whole screen that the band needs: the first one
/// in x and y, and how many. `corner`: the program takes its first group from the host; one that
/// does not runs from the screen's first. None: all of them.
pub(crate) fn band_groups(groups: [u32; 3], threads: [u32; 3], corner: bool) -> Option<([u32; 2], [u32; 3])> {
    groups_of(band()?, groups, threads, corner)
}

fn groups_of(band: [f32; 4], [x, y, z]: [u32; 3], [tx, ty, _]: [u32; 3], corner: bool) -> Option<([u32; 2], [u32; 3])> {
    // 64 or 256 threads in a row over a picture are its squares of 8 or 16 pixels.
    let (tx, ty) = match (tx, ty) {
        (64, 1) => (8, 8),
        (256, 1) => (16, 16),
        other => other,
    };
    let (w, h) = (u64::from(x) * u64::from(tx), u64::from(y) * u64::from(ty));
    // A picture in 16:9 to a group in each direction: the whole screen at some scale. In 8:9:
    // every other pixel of a row (a checkerboard), at the same place on the screen.
    let covers = |wide: u64| (w * 9).abs_diff(h * wide) <= u64::from(ty) * wide + u64::from(tx) * 9;
    if z != 1 || w < 128 || !(covers(16) || covers(8)) {
        return None;
    }
    // A group more on each side: the last one of a row or column may hang over the screen's edge.
    let span = |n: u32, from: f32, to: f32| {
        let first = ((n as f32 * from) as u32).saturating_sub(1);
        let last = ((n as f32 * to).ceil() as u32 + 1).min(n);
        (if corner { first } else { 0 }, last)
    };
    let ((x0, x1), (y0, y1)) = (span(x, band[0], band[2]), span(y, band[1], band[3]));
    Some(([x0, y0], [x1 - x0, y1 - y0, 1]))
}

/// Whether each pass is listed once in the log (`TWINPORT_PASSES`).
pub(crate) fn passes_listed() -> bool {
    static LISTED: OnceLock<bool> = OnceLock::new();
    *LISTED.get_or_init(|| std::env::var_os("TWINPORT_PASSES").is_some())
}

/// Labs: one line per program and size (groups, or the viewport of draws) while the screen is split.
pub(crate) fn note_pass(stages: &[crate::pipeline::host::Stage], how: &str, size: [u32; 3], partial: bool) {
    static SEEN: Mutex<Option<std::collections::HashSet<(String, [u32; 3])>>> = Mutex::new(None);
    let Some(last) = stages.last().filter(|_| split().is_some()) else {
        return;
    };
    let mut seen = SEEN.lock().unwrap_or_else(PoisonError::into_inner);
    if seen.get_or_insert_default().insert((last.shader.hash.to_string(), size)) {
        let t = last.translated();
        tracing::info!(
            "TwinPort pass: {} {} {how} {}x{}x{} threads {:?} partial {partial}",
            last.shader.stage, last.shader.hash, size[0], size[1], size[2], t.threads
        );
    }
}

thread_local! {
    /// The present thread's split picture, kept on the card while the frame's size and format hold.
    static COMPOSED: RefCell<Option<(u8, ID3D12Resource)>> = const { RefCell::new(None) };
}

/// Records, on the present's list, the split picture into `back` (which is
/// in the copy-destination state, `format`, the picture's size): `source`'s
/// centre band, or with whole views all of it (in the copy-source state),
/// into the half of `view`, then the whole picture. The `planes` laid over
/// the frame (the title's interface) are drawn into that half too, so each
/// half keeps its own view's: over the half with whole views, else over the
/// whole picture and only that half of them. The picture is made at the first
/// call and again for another size or format; the one it replaces is
/// returned, to hold until the list has run. None when it could not be
/// made: the caller copies `source` itself.
#[allow(clippy::too_many_arguments)]
pub(crate) fn record_split(
    host: &crate::host::Host,
    list: &ID3D12GraphicsCommandList,
    source: &ID3D12Resource,
    back: &ID3D12Resource,
    format: windows::Win32::Graphics::Dxgi::Common::DXGI_FORMAT,
    view: u8,
    layout: u8,
    planes: &[crate::dlssfg::Over],
) -> Option<Option<ID3D12Resource>> {
    // SAFETY: live textures.
    let (desc, picture) = unsafe { (source.GetDesc(), back.GetDesc()) };
    let mut replaced = None;
    let composed = COMPOSED.with(|kept| {
        let mut kept = kept.borrow_mut();
        if let Some((previous_layout, have)) = kept.as_ref() {
            // SAFETY: a live texture.
            let had = unsafe { have.GetDesc() };
            // The other half contains pixels in the old layout until that view renders.
            if *previous_layout == layout && had.Width == picture.Width && had.Height == picture.Height
                && had.Format == format
            {
                return Some(have.clone());
            }
        }
        let heap = D3D12_HEAP_PROPERTIES { Type: D3D12_HEAP_TYPE_DEFAULT, ..Default::default() };
        let made_desc = D3D12_RESOURCE_DESC {
            Dimension: D3D12_RESOURCE_DIMENSION_TEXTURE2D,
            Alignment: 0,
            Width: picture.Width,
            Height: picture.Height,
            DepthOrArraySize: 1,
            MipLevels: 1,
            Format: format,
            SampleDesc: DXGI_SAMPLE_DESC { Count: 1, Quality: 0 },
            Layout: D3D12_TEXTURE_LAYOUT_UNKNOWN,
            Flags: D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
        };
        let mut made: Option<ID3D12Resource> = None;
        // SAFETY: plain creation; a committed texture starts zeroed (black).
        unsafe {
            host.device
                .CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &made_desc, D3D12_RESOURCE_STATE_COPY_DEST, None, &mut made)
                .ok()?;
        }
        let made = made?;
        crate::hostmem::committed(crate::hostmem::Pool::Diagnostics, &heap, &made);
        tracing::info!(width = picture.Width, height = picture.Height, format = format.0, "TwinPort split screen: picture made on the card");
        replaced = kept.replace((layout, made.clone())).map(|(_, old)| old);
        Some(made)
    })?;
    let (band, [x, y]) = split_region(view, layout, desc.Width as u32, desc.Height);
    // SAFETY: an open list; live resources in the states named above.
    unsafe {
        let to = D3D12_TEXTURE_COPY_LOCATION {
            pResource: std::mem::transmute_copy(&composed),
            Type: D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
            Anonymous: D3D12_TEXTURE_COPY_LOCATION_0 { SubresourceIndex: 0 },
        };
        let from = D3D12_TEXTURE_COPY_LOCATION {
            pResource: std::mem::transmute_copy(source),
            Type: D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
            Anonymous: D3D12_TEXTURE_COPY_LOCATION_0 { SubresourceIndex: 0 },
        };
        list.CopyTextureRegion(&to, x, y, 0, &from, Some(&band));
        let mut state = D3D12_RESOURCE_STATE_COPY_DEST;
        if !planes.is_empty() {
            list.ResourceBarrier(&[crate::host::transition(&composed, state, D3D12_RESOURCE_STATE_RENDER_TARGET)]);
            state = D3D12_RESOURCE_STATE_RENDER_TARGET;
            let half = [band.right - band.left, band.bottom - band.top];
            let (at, size) = if whole(layout) { ([x, y], half) } else { ([0, 0], [picture.Width as u32, picture.Height]) };
            for plane in planes {
                crate::planes::record_at(host, list, &composed, at, size, ([x, y], half), format, &plane.0.texture, plane.1, crate::planes::Layer::Overlay);
            }
        }
        list.ResourceBarrier(&[crate::host::transition(&composed, state, D3D12_RESOURCE_STATE_COPY_SOURCE)]);
        list.CopyResource(back, &composed);
        list.ResourceBarrier(&[crate::host::transition(&composed, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST)]);
    }
    Some(replaced)
}

/// The fallback when the split picture could not be made: `source` (in
/// the copy-source state) into the top left of `back` (copy destination),
/// which may be larger.
pub(crate) fn record_copy(list: &ID3D12GraphicsCommandList, source: &ID3D12Resource, back: &ID3D12Resource) {
    // SAFETY: an open list; live resources in the states named above.
    unsafe {
        let to = D3D12_TEXTURE_COPY_LOCATION {
            pResource: std::mem::transmute_copy(back),
            Type: D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
            Anonymous: D3D12_TEXTURE_COPY_LOCATION_0 { SubresourceIndex: 0 },
        };
        let from = D3D12_TEXTURE_COPY_LOCATION {
            pResource: std::mem::transmute_copy(source),
            Type: D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
            Anonymous: D3D12_TEXTURE_COPY_LOCATION_0 { SubresourceIndex: 0 },
        };
        list.CopyTextureRegion(&to, 0, 0, 0, &from, None);
    }
}

/// Records a copy of subresource 0 of `texture` (in the copy-source state)
/// into the readback buffer `kept`, made again when the size changes.
pub(crate) fn record_read_back(
    device: &ID3D12Device,
    list: &ID3D12GraphicsCommandList,
    texture: &ID3D12Resource,
    kept: &mut Option<(ID3D12Resource, u64)>,
) -> Option<(ID3D12Resource, D3D12_PLACED_SUBRESOURCE_FOOTPRINT)> {
    let mut footprint = D3D12_PLACED_SUBRESOURCE_FOOTPRINT::default();
    let mut total = 0;
    // SAFETY: a live texture; outputs for one subresource.
    unsafe {
        let desc = texture.GetDesc();
        device.GetCopyableFootprints(&desc, 0, 1, 0, Some(&mut footprint), None, None, Some(&mut total));
    }
    let buffer = (|| {
        if let Some((buffer, size)) = kept.as_ref()
            && *size == total
        {
            return Some(buffer.clone());
        }
        let heap = D3D12_HEAP_PROPERTIES { Type: D3D12_HEAP_TYPE_READBACK, ..Default::default() };
        let desc = D3D12_RESOURCE_DESC {
            Dimension: D3D12_RESOURCE_DIMENSION_BUFFER,
            Width: total,
            Height: 1,
            DepthOrArraySize: 1,
            MipLevels: 1,
            SampleDesc: DXGI_SAMPLE_DESC { Count: 1, Quality: 0 },
            Layout: D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
            ..Default::default()
        };
        let mut buffer: Option<ID3D12Resource> = None;
        // SAFETY: plain creation.
        unsafe {
            device
                .CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, None, &mut buffer)
                .ok()?;
        }
        let buffer = buffer?;
        crate::hostmem::committed(crate::hostmem::Pool::Diagnostics, &heap, &buffer);
        *kept = Some((buffer.clone(), total));
        Some(buffer)
    })()?;
    // SAFETY: an open list; locations naming live resources.
    unsafe {
        let to = D3D12_TEXTURE_COPY_LOCATION {
            pResource: std::mem::transmute_copy(&buffer),
            Type: D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
            Anonymous: D3D12_TEXTURE_COPY_LOCATION_0 { PlacedFootprint: footprint },
        };
        let from = D3D12_TEXTURE_COPY_LOCATION {
            pResource: std::mem::transmute_copy(texture),
            Type: D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
            Anonymous: D3D12_TEXTURE_COPY_LOCATION_0 { SubresourceIndex: 0 },
        };
        list.CopyTextureRegion(&to, 0, 0, 0, &from, None);
    }
    Some((buffer, footprint))
}

/// The size the second view is sent at, scaled and turned to NV12 on the
/// card (TwinPort Remote): `TWINPORT_VIEW_SIZE` (`WxH`, default 1280x720).
/// None with `TWINPORT_VIEW_READ=rgba`: the whole picture is read back as it is.
pub(crate) fn nv12_size() -> Option<[u32; 2]> {
    static SIZE: OnceLock<Option<[u32; 2]>> = OnceLock::new();
    *SIZE.get_or_init(|| {
        if std::env::var("TWINPORT_VIEW_READ").is_ok_and(|v| v.eq_ignore_ascii_case("rgba")) {
            return None;
        }
        let size = std::env::var("TWINPORT_VIEW_SIZE").ok().and_then(|v| parse_size(&v)).unwrap_or([1280, 720]);
        tracing::info!(width = size[0], height = size[1], "TwinPort second view: sent as NV12, scaled on the card");
        Some(size)
    })
}

/// `WxH`, the width a multiple of 4 and the height of 2 (the pass writes 4x2 pixels a thread).
fn parse_size(v: &str) -> Option<[u32; 2]> {
    let (w, h) = v.trim().split_once(['x', 'X'])?;
    let (w, h) = (w.parse::<u32>().ok()?, h.parse::<u32>().ok()?);
    ((16..=4096).contains(&w) && (16..=4096).contains(&h) && w % 4 == 0 && h % 2 == 0).then_some([w, h])
}

/// The view format the pass samples `format` through: the picture's own
/// gamma-encoded values. None for others (floating, sRGB): read back whole instead.
fn nv12_source_format(format: DXGI_FORMAT) -> Option<DXGI_FORMAT> {
    use windows::Win32::Graphics::Dxgi::Common::*;
    match format {
        DXGI_FORMAT_R10G10B10A2_TYPELESS | DXGI_FORMAT_R10G10B10A2_UNORM => Some(DXGI_FORMAT_R10G10B10A2_UNORM),
        DXGI_FORMAT_R8G8B8A8_TYPELESS | DXGI_FORMAT_R8G8B8A8_UNORM => Some(DXGI_FORMAT_R8G8B8A8_UNORM),
        DXGI_FORMAT_B8G8R8A8_TYPELESS | DXGI_FORMAT_B8G8R8A8_UNORM => Some(DXGI_FORMAT_B8G8R8A8_UNORM),
        _ => None,
    }
}

// Each thread: 4x2 pixels, four bilinear taps each, BT.709 video range; Y
// rows then interleaved UV rows (NV12), straight into a buffer the CPU reads.
// A source of another shape is cropped about its centre (`scale`, `offset`
// in texture coordinates): never stretched. Rows are `pitch` bytes apart.
const NV12_HLSL: &str = r#"
#define RS "RootConstants(num32BitConstants=8, b0), DescriptorTable(SRV(t0)), UAV(u0), StaticSampler(s0, filter=FILTER_MIN_MAG_MIP_LINEAR, addressU=TEXTURE_ADDRESS_CLAMP, addressV=TEXTURE_ADDRESS_CLAMP)"
cbuffer Constants : register(b0) { uint width; uint height; uint pitch; uint unused; float2 scale; float2 offset; };
Texture2D<float4> source : register(t0);
SamplerState linear_clamp : register(s0);
RWByteAddressBuffer nv12 : register(u0);
float3 at(float2 centre) {
    float2 inv = 1.0 / float2(width, height);
    float2 uv = offset + centre * inv * scale;
    float2 q = 0.25 * inv * scale;
    float3 c = source.SampleLevel(linear_clamp, uv + float2(-q.x, -q.y), 0).rgb
             + source.SampleLevel(linear_clamp, uv + float2( q.x, -q.y), 0).rgb
             + source.SampleLevel(linear_clamp, uv + float2(-q.x,  q.y), 0).rgb
             + source.SampleLevel(linear_clamp, uv + float2( q.x,  q.y), 0).rgb;
    return saturate(c * 0.25);
}
float luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }
uint byte_of(float v) { return (uint)clamp(v * 255.0 + 0.5, 0.0, 255.0); }
[RootSignature(RS)]
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint x0 = id.x * 4, y0 = id.y * 2;
    if (x0 >= width || y0 >= height) return;
    float3 c[2][4];
    [unroll] for (uint r = 0; r < 2; r++) {
        uint packed = 0;
        [unroll] for (uint i = 0; i < 4; i++) {
            c[r][i] = at(float2(x0 + i + 0.5, y0 + r + 0.5));
            packed |= byte_of((16.0 + 219.0 * luma(c[r][i])) / 255.0) << (8 * i);
        }
        nv12.Store((y0 + r) * pitch + x0, packed);
    }
    uint uv = 0;
    [unroll] for (uint k = 0; k < 2; k++) {
        float3 m = (c[0][2 * k] + c[0][2 * k + 1] + c[1][2 * k] + c[1][2 * k + 1]) * 0.25;
        float y = luma(m);
        uv |= byte_of((128.0 + 224.0 * (m.b - y) / 1.8556) / 255.0) << (16 * k);
        uv |= byte_of((128.0 + 224.0 * (m.r - y) / 1.5748) / 255.0) << (16 * k + 8);
    }
    nv12.Store(pitch * height + id.y * pitch + x0, uv);
}
"#;

struct Nv12Pass {
    root: ID3D12RootSignature,
    pso: ID3D12PipelineState,
}

// SAFETY: D3D12 objects are free-threaded.
unsafe impl Send for Nv12Pass {}
unsafe impl Sync for Nv12Pass {}

fn nv12_pass(device: &ID3D12Device) -> Option<&'static Nv12Pass> {
    static PASS: OnceLock<Option<Nv12Pass>> = OnceLock::new();
    PASS.get_or_init(|| {
        let made = (|| -> Result<Nv12Pass, String> {
            let code = crate::host::compile(NV12_HLSL, windows::core::s!("main"), windows::core::s!("cs_5_1"))
                .map_err(|e| format!("HLSL compile: {e}"))?;
            // SAFETY: a compiled blob holding `[RootSignature(RS)]`.
            unsafe {
                let root: ID3D12RootSignature = device.CreateRootSignature(0, &code).map_err(|e| e.to_string())?;
                let pso = device
                    .CreateComputePipelineState(&D3D12_COMPUTE_PIPELINE_STATE_DESC {
                        pRootSignature: std::mem::transmute_copy(&root),
                        CS: D3D12_SHADER_BYTECODE { pShaderBytecode: code.as_ptr().cast(), BytecodeLength: code.len() },
                        ..Default::default()
                    })
                    .map_err(|e| e.to_string())?;
                Ok(Nv12Pass { root, pso })
            }
        })();
        made.inspect_err(|why| tracing::warn!("TwinPort second view: the NV12 pass failed ({why}); the picture is read back whole")).ok()
    })
    .as_ref()
}

/// Whether `texture` can go through [`record_nv12`].
pub(crate) fn nv12_ready(device: &ID3D12Device, texture: &ID3D12Resource) -> bool {
    // SAFETY: a plain query of a live texture.
    nv12_size().is_some() && nv12_source_format(unsafe { texture.GetDesc() }.Format).is_some() && nv12_pass(device).is_some()
}

/// Records the pass that scales `texture` (in a shader-resource layout) to
/// [`nv12_size`] as NV12 into a buffer (kept in `kept`, its view in `heap`;
/// both reused only after the list that last named them has run): one the
/// CPU maps, or with `card` one only the card reads (the encoder's copy,
/// `crate::nvenc`). Returns the buffer and its footprint (format NV12, the
/// luma's rows `RowPitch` apart, a multiple of 256; the chroma's half rows follow).
pub(crate) fn record_nv12(
    device: &ID3D12Device,
    list: &ID3D12GraphicsCommandList,
    texture: &ID3D12Resource,
    kept: &mut Option<(ID3D12Resource, u64)>,
    heap: &mut Option<ID3D12DescriptorHeap>,
    card: bool,
) -> Option<(ID3D12Resource, D3D12_PLACED_SUBRESOURCE_FOOTPRINT)> {
    use windows::Win32::Graphics::Dxgi::Common::DXGI_FORMAT_NV12;
    let [width, height] = nv12_size()?;
    let pass = nv12_pass(device)?;
    // SAFETY: a plain query of a live texture.
    let source = unsafe { texture.GetDesc() };
    let format = nv12_source_format(source.Format)?;
    let pitch = width.next_multiple_of(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
    let total = u64::from(pitch) * u64::from(height) * 3 / 2;
    // The kind of buffer is kept in the key's top bit.
    let key = total | u64::from(card) << 63;
    let buffer = match kept.as_ref() {
        // SAFETY: a plain query of a live buffer.
        Some((buffer, size)) if *size == key && unsafe { buffer.GetDesc() }.Flags.contains(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) => buffer.clone(),
        _ => {
            // Written by the card, read by the CPU (no copy to a read-back buffer) or by the card.
            let props = if card {
                D3D12_HEAP_PROPERTIES { Type: D3D12_HEAP_TYPE_DEFAULT, ..Default::default() }
            } else {
                D3D12_HEAP_PROPERTIES {
                    Type: D3D12_HEAP_TYPE_CUSTOM,
                    CPUPageProperty: D3D12_CPU_PAGE_PROPERTY_WRITE_BACK,
                    MemoryPoolPreference: D3D12_MEMORY_POOL_L0,
                    ..Default::default()
                }
            };
            let desc = D3D12_RESOURCE_DESC {
                Dimension: D3D12_RESOURCE_DIMENSION_BUFFER,
                Width: total,
                Height: 1,
                DepthOrArraySize: 1,
                MipLevels: 1,
                SampleDesc: DXGI_SAMPLE_DESC { Count: 1, Quality: 0 },
                Layout: D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                Flags: D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                ..Default::default()
            };
            let mut buffer: Option<ID3D12Resource> = None;
            // SAFETY: plain creation.
            unsafe {
                device
                    .CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, None, &mut buffer)
                    .ok()?;
            }
            let buffer = buffer?;
            crate::hostmem::committed(crate::hostmem::Pool::Diagnostics, &props, &buffer);
            *kept = Some((buffer.clone(), key));
            buffer
        }
    };
    if heap.is_none() {
        // SAFETY: plain creation of a one-view shader-visible heap.
        *heap = unsafe {
            device.CreateDescriptorHeap(&D3D12_DESCRIPTOR_HEAP_DESC {
                Type: D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                NumDescriptors: 1,
                Flags: D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,
                ..Default::default()
            })
        }
        .ok();
    }
    let views = heap.as_ref()?;
    let (scale, offset) = centre_crop([source.Width as u32, source.Height], [width, height]);
    let words = [width, height, pitch, 0, scale[0].to_bits(), scale[1].to_bits(), offset[0].to_bits(), offset[1].to_bits()];
    // SAFETY: a view of a live texture into a heap no running list names; an open list.
    unsafe {
        device.CreateShaderResourceView(
            texture,
            Some(&D3D12_SHADER_RESOURCE_VIEW_DESC {
                Format: format,
                ViewDimension: D3D12_SRV_DIMENSION_TEXTURE2D,
                Shader4ComponentMapping: D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
                Anonymous: D3D12_SHADER_RESOURCE_VIEW_DESC_0 { Texture2D: D3D12_TEX2D_SRV { MipLevels: 1, ..Default::default() } },
            }),
            views.GetCPUDescriptorHandleForHeapStart(),
        );
        list.SetDescriptorHeaps(&[Some(views.clone())]);
        list.SetComputeRootSignature(&pass.root);
        list.SetPipelineState(&pass.pso);
        list.SetComputeRoot32BitConstants(0, words.len() as u32, words.as_ptr().cast(), 0);
        list.SetComputeRootDescriptorTable(1, views.GetGPUDescriptorHandleForHeapStart());
        list.SetComputeRootUnorderedAccessView(2, buffer.GetGPUVirtualAddress());
        list.Dispatch((width / 4).div_ceil(8), (height / 2).div_ceil(8), 1);
    }
    let footprint = D3D12_PLACED_SUBRESOURCE_FOOTPRINT {
        Offset: 0,
        Footprint: D3D12_SUBRESOURCE_FOOTPRINT { Format: DXGI_FORMAT_NV12, Width: width, Height: height, Depth: 1, RowPitch: pitch },
    };
    Some((buffer, footprint))
}

/// The part of a `source`-sized picture the pass samples for `target`, as
/// (scale, offset) in texture coordinates: the centre at the target's shape.
fn centre_crop(source: [u32; 2], target: [u32; 2]) -> ([f32; 2], [f32; 2]) {
    let (s, t) = (source[0] as f32 / source[1] as f32, target[0] as f32 / target[1] as f32);
    let scale = if s > t { [t / s, 1.0] } else { [1.0, s / t] };
    static SAID: std::sync::Once = std::sync::Once::new();
    SAID.call_once(|| {
        tracing::info!(source_width = source[0], source_height = source[1], scale_x = scale[0], scale_y = scale[1], "TwinPort second view: framing (cropped about the centre, never stretched)")
    });
    (scale, [(1.0 - scale[0]) / 2.0, (1.0 - scale[1]) / 2.0])
}

/// The shared frame's name, header size and pixel capacity.
pub const SHARED_NAME: &str = "Local\\TwinPortSecondView";
pub const HEADER_BYTES: usize = 4096;
pub const PIXEL_BYTES: usize = 64 << 20;
pub const MAGIC: u32 = u32::from_le_bytes(*b"TPV1");

/// At the start of the shared frame. `sequence` is odd while the frame is
/// written (a seqlock): a reader copies, then checks it did not move.
#[repr(C)]
pub struct Header {
    pub magic: u32,
    pub version: u32,
    pub sequence: AtomicU64,
    /// The present's frame number (the window's counter).
    pub frame: u64,
    /// Second-view frames published since the start.
    pub published: u64,
    pub width: u32,
    pub height: u32,
    pub row_pitch: u32,
    /// The picture's DXGI format.
    pub format: u32,
    /// Microseconds since the run began, when the frame was written.
    pub written_us: u64,
}
const _: () = assert!(std::mem::size_of::<Header>() == 56);

fn shared() -> Option<*mut u8> {
    static VIEW: OnceLock<usize> = OnceLock::new();
    let at = *VIEW.get_or_init(|| {
        use windows_sys::Win32::Foundation::INVALID_HANDLE_VALUE;
        use windows_sys::Win32::System::Memory::{CreateFileMappingW, FILE_MAP_ALL_ACCESS, MapViewOfFile, PAGE_READWRITE};
        let name: Vec<u16> = SHARED_NAME.encode_utf16().chain([0]).collect();
        let size = (HEADER_BYTES + PIXEL_BYTES) as u64;
        // SAFETY: a page-file mapping of our own; the name is terminated.
        unsafe {
            let mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, std::ptr::null(), PAGE_READWRITE, (size >> 32) as u32, size as u32, name.as_ptr());
            if mapping.is_null() {
                tracing::warn!("TwinPort second view: the shared frame could not be made");
                return 0;
            }
            // The mapping stays for the run: its handle is never closed.
            let view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, 0);
            if view.Value.is_null() {
                tracing::warn!("TwinPort second view: the shared frame could not be mapped");
                return 0;
            }
            let header = &mut *(view.Value as *mut Header);
            header.magic = MAGIC;
            header.version = 1;
            tracing::info!(name = SHARED_NAME, "TwinPort second view: the shared frame is open");
            view.Value as usize
        }
    });
    (at != 0).then_some(at as *mut u8)
}

/// Writes a frame read back by [`record_read_back`] (the copy has run) to
/// the shared frame.
pub(crate) fn publish(frame: u64, buffer: &ID3D12Resource, footprint: &D3D12_PLACED_SUBRESOURCE_FOOTPRINT) {
    static START: OnceLock<std::time::Instant> = OnceLock::new();
    let f = footprint.Footprint;
    // The last row ends at its width: the buffer may be shorter than the pitch times the rows.
    // SAFETY: a live buffer.
    // NV12: the chroma's half rows follow the luma's.
    let rows = if f.Format == windows::Win32::Graphics::Dxgi::Common::DXGI_FORMAT_NV12 { f.Height as usize * 3 / 2 } else { f.Height as usize };
    let len = (f.RowPitch as usize * rows).min(unsafe { buffer.GetDesc() }.Width as usize);
    if len > PIXEL_BYTES {
        if UNPUBLISHED.fetch_add(1, Ordering::Relaxed) == 0 {
            tracing::warn!(width = f.Width, height = f.Height, "TwinPort second view: the picture is larger than the shared frame");
        }
        return;
    }
    let Some(base) = shared() else { return };
    let started = std::time::Instant::now();
    let mut data = std::ptr::null_mut();
    // SAFETY: the copy has run (the list was waited for); the mapping spans
    // the footprint's rows; the shared frame holds `PIXEL_BYTES` after its header.
    unsafe {
        if buffer.Map(0, Some(&D3D12_RANGE { Begin: 0, End: len }), Some(&mut data)).is_err() {
            UNPUBLISHED.fetch_add(1, Ordering::Relaxed);
            return;
        }
        let header = &mut *(base as *mut Header);
        let sequence = header.sequence.load(Ordering::Relaxed);
        header.sequence.store(sequence | 1, Ordering::Relaxed);
        fence(Ordering::Release);
        header.frame = frame;
        header.published += 1;
        header.width = f.Width;
        header.height = f.Height;
        header.row_pitch = f.RowPitch;
        header.format = f.Format.0 as u32;
        header.written_us = START.get_or_init(std::time::Instant::now).elapsed().as_micros() as u64;
        std::ptr::copy_nonoverlapping(data.cast::<u8>(), base.add(HEADER_BYTES), len);
        header.sequence.store((sequence | 1) + 1, Ordering::Release);
        buffer.Unmap(0, Some(&D3D12_RANGE { Begin: 0, End: 0 }));
    }
    PUBLISH_US.fetch_add(started.elapsed().as_micros() as u64, Ordering::Relaxed);
    PUBLISHED.fetch_add(1, Ordering::Relaxed);
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn the_band_covers_what_the_split_shows_and_its_guard() {
        // 2560x1440 top and bottom, 64 pixels: rows 296 to 1144.
        let band = band_of(TOP_BOTTOM, [2560, 1440], 64.0).unwrap();
        let r = rect_of(band, 2560, 1440);
        assert!((295..=296).contains(&r.top) && (1144..=1145).contains(&r.bottom) && (r.left, r.right) == (0, 2560));
        // 8x8 groups: rows 36 to 144 of 180 at most one more each side, all columns.
        let ([x0, y0], [x, y, z]) = groups_of(band, [320, 180, 1], [8, 8, 1], true).unwrap();
        assert!((x0, x, z) == (0, 320, 1) && y0 * 8 <= 296 && (y0 + y) * 8 >= 1144 && y <= 110);
        // Without a first group of the host's: from the top.
        assert_eq!(groups_of(band, [320, 180, 1], [8, 8, 1], false).unwrap().0, [0, 0]);
        // A checkerboard's half rows, and squares of 8 pixels as 64 threads in a row: the same rows.
        assert_eq!(groups_of(band, [160, 180, 1], [8, 8, 1], true).unwrap(), ([0, y0], [160, y, 1]));
        assert_eq!(groups_of(band, [320, 180, 1], [64, 1, 1], true).unwrap(), ([0, y0], [320, y, 1]));
        // A shadow map and a volume run whole.
        assert!(groups_of(band, [256, 256, 1], [8, 8, 1], true).is_none());
        assert!(groups_of(band, [320, 180, 64], [8, 8, 1], true).is_none());
        let side = rect_of(band_of(SIDE_BY_SIDE, [2560, 1440], 64.0).unwrap(), 2560, 1440);
        assert!(side.left <= 576 && side.right >= 1984 && (side.top, side.bottom) == (0, 1440));
        // The upscaler's band: whole pixels on both sides, the same ratio.
        let [[x, y, w, h], to] = upscale_rects(band, [2560, 1440], [3840, 2160]).unwrap();
        assert!((x, w) == (0, 2560) && y <= 296 && y + h >= 1144 && h < 880);
        assert_eq!(to, [0, y * 3 / 2, 3840, h * 3 / 2]);
        // Whole views hide nothing: nothing to leave out.
        assert!(band_of(SIDE_BY_SIDE_WHOLE, [2560, 1440], 64.0).is_none());
        let full = windows::Win32::Foundation::RECT { left: 0, top: 0, right: 2560, bottom: 200 };
        let none = held(&full, &r);
        assert!(none.bottom == none.top);
    }

    #[test]
    fn a_picture_of_another_shape_is_cropped_not_stretched() {
        assert_eq!(centre_crop([3840, 2160], [1280, 720]), ([1.0, 1.0], [0.0, 0.0]));
        let (scale, offset) = centre_crop([5120, 1440], [1280, 720]);
        assert!((scale[0] - 0.5).abs() < 1e-6 && scale[1] == 1.0 && (offset[0] - 0.25).abs() < 1e-6);
        let (scale, offset) = centre_crop([1280, 1024], [1280, 720]);
        assert!(scale[0] == 1.0 && (scale[1] - 0.703125).abs() < 1e-3 && (offset[1] - 0.1484375).abs() < 1e-3);
    }

    #[test]
    fn the_sent_size_is_one_the_pass_can_write() {
        assert_eq!(parse_size("1280x720"), Some([1280, 720]));
        assert_eq!(parse_size(" 1600X900 "), Some([1600, 900]));
        assert_eq!(parse_size("1282x720"), None);
        assert_eq!(parse_size("1280x721"), None);
        assert_eq!(parse_size("8x8"), None);
        assert_eq!(parse_size("1280"), None);
    }

    /// The viewer (`twinport/viewer/second_view.cpp`) reads these offsets.
    #[test]
    fn the_shared_header_keeps_its_layout() {
        use std::mem::offset_of;
        assert_eq!(
            [offset_of!(Header, sequence), offset_of!(Header, frame), offset_of!(Header, published), offset_of!(Header, width),
             offset_of!(Header, height), offset_of!(Header, row_pitch), offset_of!(Header, format), offset_of!(Header, written_us)],
            [8, 16, 24, 32, 36, 40, 44, 48]
        );
        assert_eq!(MAGIC, 0x3156_5054);
    }

    #[test]
    fn each_half_shows_the_centre_band_of_its_view() {
        let (b, at) = split_region(SECOND, TOP_BOTTOM, 3840, 2160);
        assert_eq!((b.left, b.top, b.right, b.bottom, at), (0, 540, 3840, 1620, [0, 1080]));
        let (b, at) = split_region(MAIN, TOP_BOTTOM, 3840, 2160);
        assert_eq!((b.top, b.bottom, at), (540, 1620, [0, 0]));
        let (b, at) = split_region(SECOND, SIDE_BY_SIDE, 2560, 1440);
        assert_eq!((b.left, b.top, b.right, b.bottom, at), (640, 0, 1920, 1440, [1280, 0]));
        // Odd sizes: the band fits the frame and the half fits the picture.
        let (b, at) = split_region(SECOND, TOP_BOTTOM, 1366, 767);
        assert!(b.bottom <= 767 && at[1] + (b.bottom - b.top) == 767);
    }

    #[test]
    fn screen_textures_have_the_frames_shape() {
        // 16:9, its DLSS Quality render size (1712x960) and halves of it; not a square map.
        for at in [[2560, 1440], [1712, 960], [856, 480], [428, 240]] {
            assert!(shaped_as([2560, 1440], at), "{at:?}");
        }
        assert!(!shaped_as([2560, 1440], [2048, 2048]) && !shaped_as([2560, 1440], [54, 30]));
        // 21:9 and 32:9 frames: theirs, no longer none at all.
        assert!(shaped_as([3440, 1440], [2288, 960]) && shaped_as([3440, 1440], [1144, 480]));
        assert!(shaped_as([5120, 1440], [3408, 960]) && shaped_as([7680, 2160], [5120, 1440]));
        assert!(!shaped_as([3440, 1440], [2560, 1440]) && !shaped_as([5120, 1440], [2048, 1024]));
    }

    #[test]
    fn whole_views_fill_a_picture_twice_as_large() {
        // Two 2560x1440 views side by side on a 5120x1440 screen.
        assert_eq!(picture(Some((MAIN, SIDE_BY_SIDE_WHOLE)), [2560, 1440]), [5120, 1440]);
        assert_eq!(picture(Some((SECOND, TOP_BOTTOM_WHOLE)), [2560, 720]), [2560, 1440]);
        assert_eq!(picture(Some((SECOND, SIDE_BY_SIDE)), [2560, 1440]), [2560, 1440]);
        assert_eq!(picture(None, [2560, 1440]), [2560, 1440]);
        let (b, at) = split_region(SECOND, SIDE_BY_SIDE_WHOLE, 2560, 1440);
        assert_eq!((b.left, b.top, b.right, b.bottom, at), (0, 0, 2560, 1440, [2560, 0]));
        let (b, at) = split_region(MAIN, SIDE_BY_SIDE_WHOLE, 2560, 1440);
        assert_eq!((b.right, b.bottom, at), (2560, 1440, [0, 0]));
        let (_, at) = split_region(SECOND, TOP_BOTTOM_WHOLE, 2560, 720);
        assert_eq!(at, [0, 720]);
        assert!(whole(SIDE_BY_SIDE_WHOLE) && whole(TOP_BOTTOM_WHOLE) && !whole(SIDE_BY_SIDE) && !whole(VIEWER));
    }

    #[test]
    fn a_summary_gives_the_rate_and_the_slow_frames() {
        assert_eq!(summary(&mut []), None);
        let mut even = vec![33.3f32; 100];
        let s = summary(&mut even).unwrap();
        assert!((s.fps - 30.03).abs() < 0.1 && (s.low_fps - s.fps).abs() < 0.01);
        // One frame in a hundred at 100 ms: the 1% low is 10 fps.
        let mut once = vec![20.0f32; 99];
        once.push(100.0);
        let s = summary(&mut once).unwrap();
        assert!((s.low_fps - 10.0).abs() < 0.01 && s.p99_ms == 20.0);
    }

    /// One test for the whole chain: the statics are shared.
    #[test]
    fn a_second_view_tick_reaches_its_present() {
        assert_eq!(present_view(), MAIN, "nothing before the script host names a view");
        // Tick A, then tick B: each flipped, posted and submitted in turn.
        for view in [MAIN, SECOND, MAIN] {
            tick_view(view);
            frame_built();
            frame_built(); // a second flip in the tick takes nothing
            frame_posted(0);
            submit_begin();
            assert_eq!(present_view(), view);
        }
        // Two frames posted before the submit thread runs either.
        tick_view(SECOND);
        frame_built();
        frame_posted(0);
        tick_view(MAIN);
        frame_built();
        frame_posted(0);
        submit_begin();
        assert_eq!(present_view(), SECOND);
        submit_begin();
        assert_eq!(present_view(), MAIN);
        // A record shown again has no submission, so no view is consumed.
        frame_posted(7);
        assert_eq!(present_view(), MAIN);
        // A repeated record consumes and discards its pending view, like Reflex.
        tick_view(SECOND);
        frame_built();
        frame_posted(7);
        frame_posted(0);
        submit_begin();
        assert_eq!(present_view(), MAIN);
        tick_view(SECOND);
        frame_built();
        frame_posted(0);
        submit_begin();
        assert_eq!(present_view(), SECOND);
    }
}
