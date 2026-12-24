//! Optional observer of Cordial's frame_pacing ring. All work runs on a
//! background thread. The producer never waits for a report or a file.
use std::fs::{self, OpenOptions};
use std::io::{self, Write};
use std::os::unix::fs::OpenOptionsExt;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU32, AtomicUsize, Ordering};
use std::thread;
use std::time::Duration;

#[repr(C)]
struct Summary {
    frames: u64,
    fps: f64,
    p50_us: u32,
    p99_us: u32,
    max_us: u32,
}

#[link(name = "stain_meter", kind = "static")]
extern "C" {
    fn stain_meter_summary(intervals: *const u32, len: usize) -> Summary;
    fn stain_last_trap_code() -> i32;
}

pub fn start(head: &'static AtomicUsize, ring: &'static [AtomicU32]) {
    let Some(path) = std::env::var_os("STAIN_METER")
        .map(PathBuf::from)
        .filter(|p| p.is_absolute())
    else {
        return;
    };
    let _ = thread::Builder::new().name("stain-meter".into()).spawn(move || {
        let mut last = 0;
        let mut samples = Vec::with_capacity(ring.len());
        loop {
            thread::sleep(Duration::from_millis(if last == 0 { 500 } else { 2000 }));
            let total = head.load(Ordering::Relaxed);
            if total == last {
                continue;
            }
            // HEAD advances before the slot is written. Like Cordial's summary,
            // this is a snapshot, possibly one frame behind. Skip a moving ring.
            samples.clear();
            samples.extend(ring.iter().take(total).map(|us| us.load(Ordering::Relaxed)));
            if head.load(Ordering::Relaxed) != total {
                continue;
            }
            // SAFETY: local copy stays immutable for this synchronous call.
            // Summary matches the C header emitted by Blood for this target.
            let (s, trap) = unsafe {
                (
                    stain_meter_summary(samples.as_ptr(), samples.len()),
                    stain_last_trap_code(),
                )
            };
            if trap == 0 && s.frames > 0 && publish(&path, total, &s).is_ok() {
                last = total;
            }
        }
    });
}

fn publish(path: &Path, total: usize, s: &Summary) -> io::Result<()> {
    let tmp = path.with_file_name(format!(".stain-meter-{}.tmp", std::process::id()));
    let mut file = OpenOptions::new().write(true).create_new(true).mode(0o600).open(&tmp)?;
    let ms = |us: u32| f64::from(us) / 1000.0;
    let result = writeln!(
        file,
        r#"{{"total_frames":{},"frames":{},"fps":{:.3},"p50_ms":{:.3},"p99_ms":{:.3},"max_ms":{:.3}}}"#,
        total,
        s.frames,
        s.fps,
        ms(s.p50_us),
        ms(s.p99_us),
        ms(s.max_us)
    )
    .and_then(|_| fs::rename(&tmp, path));
    if result.is_err() {
        let _ = fs::remove_file(tmp);
    }
    result
}
