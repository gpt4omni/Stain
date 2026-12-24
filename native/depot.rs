//! Android's AAssetManager adapter for unmodified packages. A single immutable
//! directory shared by all threads, with a separate one-shot cell per entry.
use super::{ApkReader, Manager, MANAGER};
use std::collections::HashMap;
use std::fs::OpenOptions;
use std::io::Read;
use std::os::fd::AsRawFd;
use std::os::unix::fs::OpenOptionsExt;
use std::path::{Component, Path, PathBuf};
use std::sync::OnceLock;
use std::time::Instant;
use zip::ZipArchive;

#[link(name = "stain_depot", kind = "static")]
#[link(name = "z-ng")]
extern "C" {
    fn stain_map(fd: i32, size: u64, file_size: u64, expected_crc: u32) -> u64;
    fn stain_depot_last_trap_code() -> i32;
}

struct Slot {
    index: usize,
    bytes: OnceLock<Option<&'static [u8]>>,
}

struct Directory {
    root: PathBuf,
    slots: HashMap<String, Slot>,
}

static DIRECTORY: OnceLock<Option<Directory>> = OnceLock::new();
static ROOT: OnceLock<PathBuf> = OnceLock::new();
static MAPPED: std::sync::atomic::AtomicUsize = std::sync::atomic::AtomicUsize::new(0);

pub(super) fn root(dir: &Path) {
    let _ = ROOT.set(dir.to_owned());
}

fn directory(manager: &Manager) -> Option<&'static Directory> {
    DIRECTORY
        .get_or_init(|| {
            if std::env::var_os("STAIN_ZIP_ONLY").is_some() {
                return None;
            }
            let root = ROOT.get()?.clone();
            let zip = manager.archive()?;
            let slots = zip
                .file_names()
                .filter_map(|path| {
                    let name = path.strip_prefix("assets/")?;
                    if name.is_empty()
                        || name.ends_with('/')
                        || !Path::new(name)
                            .components()
                            .all(|part| matches!(part, Component::Normal(_)))
                    {
                        return None;
                    }
                    Some((
                        name.to_owned(),
                        Slot {
                            index: zip.index_for_name(path)?,
                            bytes: OnceLock::new(),
                        },
                    ))
                })
                .collect();
            Some(Directory { root, slots })
        })
        .as_ref()
}

fn mapped(path: &Path, size: u64, crc: u32) -> Option<&'static [u8]> {
    let file = OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_NOFOLLOW | libc::O_NONBLOCK)
        .open(path)
        .ok()?;
    let meta = file.metadata().ok()?;
    if !meta.is_file() {
        return None;
    }
    // SAFETY: the file stays open through the call. The generated C header
    // has the same scalar layout. Blood returns zero on mapping or CRC failure.
    unsafe {
        let addr = stain_map(file.as_raw_fd(), size, meta.len(), crc);
        if addr == 0 || stain_depot_last_trap_code() != 0 {
            return None;
        }
        // The build directory is immutable for the lifetime of a session.
        // Atomic updates only change 'current'. No mapping is unmapped while
        // an Android asset handle or a borrowed buffer can still exist.
        MAPPED.fetch_add(size as usize, std::sync::atomic::Ordering::Relaxed);
        Some(std::slice::from_raw_parts(addr as *const u8, size as usize))
    }
}

fn load(
    mut archive: ZipArchive<ApkReader>,
    index: usize,
    root: &Path,
    name: &str,
) -> Option<&'static [u8]> {
    let mut entry = archive.by_index(index).ok()?;
    if entry.size() >= 16384 {
        if let Some(bytes) = mapped(&root.join(name), entry.size(), entry.crc32()) {
            return Some(bytes);
        }
    }
    let mut data = Vec::with_capacity(entry.size() as usize);
    entry.read_to_end(&mut data).ok()?;
    Some(data.leak())
}

pub(super) fn read(manager: &Manager, name: &str) -> Option<&'static [u8]> {
    let Some(dir) = directory(manager) else {
        return manager.read_zip(name);
    };
    let slot = dir.slots.get(name)?;
    *slot
        .bytes
        .get_or_init(|| load(manager.archive()?, slot.index, &dir.root, name))
}

// Offline workload over a locally verified APK. No client code runs here.
// Time only the reads, then compare every result with a separate ZIP decode.
pub fn benchmark() -> Result<(), String> {
    let manager = MANAGER.get().ok_or("no APK")?;
    let names = super::apk_asset_names()?;
    let mut reference = manager.archive().ok_or("no archive")?;
    let t = Instant::now();
    let mut total = 0;
    for name in &names {
        total += manager.read(name).ok_or("asset missing")?.len();
    }
    let cold = t.elapsed().as_micros();
    let t = Instant::now();
    for _ in 0..64 {
        for name in &names {
            std::hint::black_box(manager.read(name).ok_or("cache miss")?);
        }
    }
    let warm = t.elapsed().as_micros();
    for name in &names {
        let mut bytes = Vec::new();
        let mut entry = reference
            .by_name(&format!("assets/{name}"))
            .map_err(|e| e.to_string())?;
        entry.read_to_end(&mut bytes).map_err(|e| e.to_string())?;
        if Some(bytes.as_slice()) != manager.read(name) {
            return Err("asset mismatch".into());
        }
    }
    let mapped = MAPPED.load(std::sync::atomic::Ordering::Relaxed);
    println!(
        r#"{{"assets":{},"bytes":{total},"mapped_bytes":{mapped},"first_us":{cold},"repeat64_us":{warm},"verified":true}}"#,
        names.len()
    );
    Ok(())
}
