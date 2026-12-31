// SPDX-License-Identifier: GPL-3.0-or-later

use std::ffi::c_void;
use std::os::windows::ffi::OsStrExt;
use std::path::{Path, PathBuf};
use std::sync::OnceLock;
use std::sync::mpsc::{self, SyncSender};

const SUPPORTED_TIMESTAMP: u32 = 1_794_606_036;
pub(crate) const SUPPORTED_TITLE_HASH: &str =
    "b99f876b74d4a77f03af5f878223b27bd647b5c35a79d5decd9f716504239e93";
const DLL_LOAD_DIR_AND_DEFAULT_DIRS: u32 = 0x1100;
static WORLD_READY: OnceLock<SyncSender<()>> = OnceLock::new();

#[repr(C)]
struct TitleInfo {
    struct_size: u32,
    version: u32,
    image_base: *mut c_void,
    image_size: u64,
    exe_path: *const u16,
}

const _: () = assert!(std::mem::size_of::<TitleInfo>() == 32);
type HostedStart = unsafe extern "C" fn(*const TitleInfo) -> i32;

#[link(name = "kernel32")]
unsafe extern "system" {
    fn LoadLibraryExW(path: *const u16, file: *mut c_void, flags: u32) -> *mut c_void;
    fn GetProcAddress(module: *mut c_void, name: *const u8) -> *const c_void;
    fn FreeLibrary(module: *mut c_void) -> i32;
}

fn folder() -> std::io::Result<PathBuf> {
    if let Some(dir) = std::env::var_os("VICTORY_SCRIPTHOOK_DIR").filter(|v| !v.is_empty()) {
        return PathBuf::from(dir).canonicalize();
    }
    std::env::current_exe()?.with_file_name("").canonicalize()
}

/// Left and right with whole views puts two title frames side by side, so a
/// frame wider than 16:9 (Ultrawide, or the 21:9 the launcher defaults to on
/// a 32:9 screen) would make a strip twice too wide. This process then asks
/// for a 16:9 frame of the same height; the player's settings stay as they
/// are. Call first in `main`, before any other thread.
pub(crate) fn fit_whole_views() -> Option<(u32, u32)> {
    // Runs before configure_for_run sets VICTORY_SCRIPTHOOK.
    if !asked().ok()? {
        return None;
    }
    // The package root, two folders above the runner's; its file as the plugin reads it.
    let layout = folder().ok()?.ancestors().nth(2).map(|root| root.join("twinport-second-view.cfg"))?;
    let layout = std::fs::read_to_string(layout).ok()?;
    if !["side-by-side", "whole"].iter().all(|word| layout.split_whitespace().any(|w| w == *word)) {
        return None;
    }
    let asked = std::env::var("LARP_RESOLUTION").ok().and_then(|text| {
        let (w, h) = text.trim().split_once(['x', 'X'])?;
        Some((w.parse().ok()?, h.parse().ok()?))
    });
    let ultrawide = std::env::var("LARP_ULTRAWIDE").is_ok_and(|v| v.trim() == "1");
    let frame = match asked {
        Some(size) => size,
        None if ultrawide => larp_ultrawide::screen_size()?,
        None => return None,
    };
    let (w, h) = whole_view_size(frame);
    if (w, h) == frame && !ultrawide {
        return None;
    }
    // SAFETY: first lines of main, no other thread has started yet.
    unsafe {
        std::env::set_var("LARP_RESOLUTION", format!("{w}x{h}"));
        std::env::set_var("LARP_ULTRAWIDE", "0");
    }
    Some((w, h))
}

/// FSR and XeSS from the player's VODKA folder, which `LARP_SDL_PATH` names: the VODKA
/// launcher points both paths beside the co-op runner, where the package has neither.
/// Call it before any other thread starts.
pub(crate) fn find_upscalers() {
    let Some(vodka) = std::env::var_os("LARP_SDL_PATH").filter(|p| !p.is_empty()) else { return };
    for (name, folder, library) in [
        ("LARP_FSR_PATH", "fsr", "amd_fidelityfx_loader_dx12.dll"),
        ("LARP_XESS_PATH", "xess", "libxess.dll"),
    ] {
        let there = std::env::var_os(name).is_some_and(|p| std::path::Path::new(&p).join(library).is_file());
        let folder = std::path::Path::new(&vodka).join(folder);
        if !there && folder.join(library).is_file() {
            // SAFETY: first lines of main, no other thread has started yet.
            unsafe { std::env::set_var(name, folder) };
        }
    }
}

/// The frame of one whole view: `frame` itself up to 16:9, else the largest
/// 16:9 size the title lists that is no taller.
fn whole_view_size(frame: (u32, u32)) -> (u32, u32) {
    if u64::from(frame.0) * 9 * 20 <= u64::from(frame.1) * 16 * 21 {
        return frame;
    }
    [(3840, 2160), (2560, 1440), (1920, 1080)].into_iter().find(|size| size.1 <= frame.1).unwrap_or((1280, 720))
}

pub(crate) fn enabled() -> bool {
    std::env::var_os("VICTORY_SCRIPTHOOK").as_deref() == Some("1".as_ref())
}

fn external_mods_dir() -> Option<&'static Path> {
    static MODS: OnceLock<Option<PathBuf>> = OnceLock::new();
    MODS.get_or_init(|| {
        if std::env::var("LARP_NO_MODS").is_ok_and(|value| value.trim() == "1") {
            return None;
        }
        let preference = folder().ok()?.join("coop-external-mods.txt");
        let path = match std::fs::read_to_string(&preference) {
            Ok(value) => value,
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => return None,
            Err(error) => {
                eprintln!("VODKA Local Co-op: could not read external mods preference: {error}");
                return None;
            }
        };
        let path = Path::new(path.trim());
        if path.is_absolute() && path.is_dir() {
            Some(path.to_path_buf())
        } else {
            eprintln!("VODKA Local Co-op: external mods directory is unavailable.");
            None
        }
    })
    .as_deref()
}

pub(crate) fn schedule_external_mods() {
    let Some(reference) = external_mods_dir() else { return };
    let (ready, wait) = mpsc::sync_channel(1);
    if WORLD_READY.set(ready).is_ok() {
        std::thread::spawn(move || {
            if wait.recv().is_ok() {
                eprintln!("VODKA Local Co-op: loading external mods after entering the world.");
                crate::mods::load_coop_mods(reference);
            }
        });
    }
}

/// Called once by the co-op script after the first visible offline gameplay.
/// Native DLL startup runs on the worker, outside the title's script callback.
#[unsafe(no_mangle)]
pub extern "C" fn vodka_coop_world_ready() {
    if let Some(ready) = WORLD_READY.get() {
        let _ = ready.try_send(());
    }
}

/// TwinPort, experimental: the co-op script host names the view of the
/// frame the update thread is building (0 the window's, 1 the second
/// player's), from inside the game tick (`larp_gpu::coopview`).
#[unsafe(no_mangle)]
pub extern "C" fn vodka_coop_tick_view(view: u32) {
    larp_hle::coopview::tick_view(if view == 1 { larp_hle::coopview::SECOND } else { larp_hle::coopview::MAIN });
}

/// TwinPort, experimental: how the co-op script shows the second view (0
/// a separate viewer, 1 split top and bottom, 2 side by side), and whether
/// each view keeps its DLSS history (`larp_gpu::coopview::set_layout`).
#[unsafe(no_mangle)]
pub extern "C" fn vodka_coop_split_layout(layout: u32, keep_history: u32) {
    // Bit 0: each view's DLSS history kept; bit 1: each view's state on the card kept apart (TwinPort Labs).
    larp_hle::coopview::set_layout(u8::try_from(layout).unwrap_or(u8::MAX), keep_history & 1 != 0, keep_history & 2 != 0);
}

/// Co-op asked for this run: `VICTORY_SCRIPTHOOK`, else the runner's own name.
fn asked() -> anyhow::Result<bool> {
    Ok(match std::env::var_os("VICTORY_SCRIPTHOOK") {
        Some(value) => value == "1",
        None => std::env::current_exe()?
            .file_name()
            .is_some_and(|name| name.eq_ignore_ascii_case("vodka-coop.exe")),
    })
}

/// A custom executable chosen in the VODKA launcher keeps the launcher's
/// environment. The portable script can still explicitly select Play or Solo.
pub(crate) fn configure_for_run() -> anyhow::Result<bool> {
    if !asked()? {
        return Ok(false);
    }
    let root = folder()?;
    for file in [
        "shvi/shvi_core.dll",
        "shvi/plugins/story_probe.asi",
        "shvi/natives/1794606036.json",
    ] {
        anyhow::ensure!(
            root.join(file).is_file(),
            "VODKA Local Co-op: missing {file} in {}",
            root.display()
        );
    }
    // SAFETY: this is Windows, where concurrent environment access is supported.
    unsafe {
        std::env::set_var("VICTORY_SCRIPTHOOK", "1");
        std::env::set_var("LARP_NV_PROFILE", "0");
        let enabled = if external_mods_dir().is_some() { "1" } else { "0" };
        std::env::set_var("LARP_COOP_EXTERNAL_MODS", enabled);
    }
    Ok(true)
}

fn wide(path: &Path) -> Vec<u16> {
    path.as_os_str().encode_wide().chain([0]).collect()
}

/// Start the locally installed trainer core once the supported image is mapped
/// and bound, before the title runs. When disabled, perform no filesystem work.
pub(crate) fn start(title_dir: &Path, base: usize, size: u64, timestamp: u32) -> bool {
    if !enabled() {
        return false;
    }
    if timestamp != SUPPORTED_TIMESTAMP {
        eprintln!("ScriptHook VI skipped: unsupported title timestamp {timestamp}.");
        return false;
    }
    if !larp_hle::modules::gameinput::prepare_local_coop_input() {
        eprintln!("VODKA Local Co-op disabled: the controller exchange was unavailable.");
        return false;
    }
    let paths = || -> std::io::Result<_> {
        let game = title_dir.canonicalize()?;
        let root = folder()?;
        let shvi = root.join("shvi").canonicalize()?;
        let dll = shvi.join("shvi_core.dll").canonicalize()?;
        if root.starts_with(&game) || !shvi.starts_with(&root) || !dll.starts_with(&shvi) {
            return Err(std::io::Error::other(
                "ScriptHook VI must be outside the game folder",
            ));
        }
        Ok((root, dll))
    };
    let (root, dll) = match paths() {
        Ok(paths) => paths,
        Err(error) => {
            eprintln!("ScriptHook VI skipped: {error}.");
            return false;
        }
    };

    // SAFETY: the absolute path is nul-terminated and all loader arguments are valid.
    let module = unsafe {
        LoadLibraryExW(
            wide(&dll).as_ptr(),
            std::ptr::null_mut(),
            DLL_LOAD_DIR_AND_DEFAULT_DIRS,
        )
    };
    if module.is_null() {
        eprintln!(
            "ScriptHook VI could not load the local core: {}.",
            std::io::Error::last_os_error()
        );
        return false;
    }
    // SAFETY: this is a live module and the export name is a C string.
    let entry = unsafe { GetProcAddress(module, c"victory_on_title_mapped".as_ptr().cast()) };
    if entry.is_null() {
        // SAFETY: no exported function has been called and this is our loader reference.
        unsafe { FreeLibrary(module) };
        eprintln!("ScriptHook VI skipped: the local core has no hosted startup export.");
        return false;
    }

    // The fake title path selects the local shvi directory. Keep it for the
    // life of the process, including any deferred initialization by the core.
    let path = Box::leak(wide(&root.join("game_scarlett_master.exe")).into_boxed_slice());
    let info = TitleInfo {
        struct_size: std::mem::size_of::<TitleInfo>() as u32,
        version: 1,
        image_base: base as *mut c_void,
        image_size: size,
        exe_path: path.as_ptr(),
    };
    // SAFETY: the named export has the published hosted ABI. The caller keeps
    // the bound image mapped throughout execution. Keep the loaded DLL alive
    // because hosted startup may have started a worker or installed callbacks.
    let result = unsafe { std::mem::transmute::<*const c_void, HostedStart>(entry)(&info) };
    if result == 0 {
        eprintln!(
            "ScriptHook VI accepted hosted startup. See the local shvi.log for initialization."
        );
    } else {
        eprintln!(
            "ScriptHook VI rejected hosted startup with code {result}. Continuing the title."
        );
    }
    result == 0
}

#[cfg(test)]
mod whole_view_tests {
    use super::whole_view_size;

    #[test]
    fn a_whole_view_is_never_wider_than_16_9() {
        // 32:9 and 21:9 screens, and 3840x1600 whose height the title does not list.
        for (asked, view) in [
            ((5120, 1440), (2560, 1440)),
            ((3440, 1440), (2560, 1440)),
            ((7680, 2160), (3840, 2160)),
            ((3840, 1080), (1920, 1080)),
            ((3840, 1600), (2560, 1440)),
            // 16:9 and 16:10 are left alone.
            ((2560, 1440), (2560, 1440)),
            ((3840, 2160), (3840, 2160)),
            ((2560, 1600), (2560, 1600)),
        ] {
            assert_eq!(whole_view_size(asked), view, "{asked:?}");
            assert!(larp_game::settings::title_lists(view.0, view.1) || view == (2560, 1600));
        }
    }
}
