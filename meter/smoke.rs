#[path = "../native/meter.rs"]
mod meter;

use std::fs;
use std::os::unix::fs::PermissionsExt;
use std::path::Path;
use std::sync::atomic::{AtomicU32, AtomicUsize, Ordering::Relaxed};
use std::thread::sleep;
use std::time::{Duration, Instant};

static HEAD: AtomicUsize = AtomicUsize::new(2);
static RING: [AtomicU32; 2] = [AtomicU32::new(10000), AtomicU32::new(90000)];

fn expect(path: &Path, expected: &str, previous: &str) {
    let limit = Instant::now() + Duration::from_secs(6);
    while Instant::now() < limit {
        if let Ok(report) = fs::read_to_string(path) {
            if report.trim() == expected {
                println!("{expected}");
                return;
            }
            assert!(!previous.is_empty());
            assert_eq!(report.trim(), previous, "partial or incorrect snapshot");
        }
        sleep(Duration::from_millis(20));
    }
    panic!("timed out waiting for {expected}");
}

fn main() {
    let path = std::env::var_os("STAIN_METER").unwrap();
    let path = Path::new(&path);
    meter::start(&HEAD, &RING);
    if path.is_relative() {
        sleep(Duration::from_millis(750));
        assert!(!path.exists());
        return;
    }
    let first = r#"{"total_frames":2,"frames":2,"fps":20.000,"p50_ms":10.000,"p99_ms":90.000,"max_ms":90.000}"#;
    let next = r#"{"total_frames":4,"frames":2,"fps":100.000,"p50_ms":10.000,"p99_ms":10.000,"max_ms":10.000}"#;
    expect(path, first, "");
    assert_eq!(fs::metadata(path).unwrap().permissions().mode() & 0o777, 0o600);
    RING[1].store(10000, Relaxed);
    HEAD.store(4, Relaxed);
    expect(path, next, first);
}
