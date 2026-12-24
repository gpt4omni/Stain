// Compiled alongside the pristine and patched Cordial files in a temporary tree.
#![allow(dead_code)]
mod baseline;
mod bc_encode;
mod etc_decode;

use std::hint::black_box;
use std::time::Instant;

fn synthetic(n: usize) -> Vec<u8> {
    let mut v = 0x54018437_u32;
    (0..n)
        .map(|_| {
            v = v.wrapping_mul(1664525).wrapping_add(1013904223);
            (v >> 24) as u8
        })
        .collect()
}

#[test]
fn selectors_tables_flip_punchthrough_and_clamp() {
    for base in [0, 0x20, 0x80, 0xf8, 0xff] {
        for word in 0..=255 {
            for bits in [0u32, 0xffff, 0xffff0000, u32::MAX, 0x33cc5aa5] {
                let [a, b, c, d] = bits.to_be_bytes();
                let block = [base, base, base, word, a, b, c, d];
                for punch in [false, true] {
                    let mut before = [[1; 4]; 16];
                    let mut after = [[2; 4]; 16];
                    baseline::decode_etc2_rgb(&block, punch, &mut before);
                    etc_decode::decode_etc2_rgb(&block, punch, &mut after);
                    assert_eq!(before, after, "block {block:?} punch {punch}");
                }
            }
        }
    }
}

// The two Rust modules have separate types for the same ETC format.
macro_rules! decode {
    ($module:ident, $format:ident, $data:expr, $w:expr, $h:expr, $padding:expr, $dst:expr) => {{
        let src = $module::Surface {
            data: $data,
            row_blocks: $w.div_ceil(4) + $padding,
            rows_of_blocks: $h.div_ceil(4),
        };
        $module::decode_region($module::EtcFormat::$format, &src, $w, $h, $dst).unwrap();
    }};
}

#[test]
fn padded_rows_and_cropped_edges() {
    let data = synthetic(65536);
    for w in 1usize..=21 {
        for h in 1usize..=21 {
            for padding in [0, 3] {
                macro_rules! compare {
                    ($format:ident) => {{
                        let size = w * h * baseline::EtcFormat::$format.texel_bytes();
                        let mut before = vec![0x55; size + 16];
                        let mut after = before.clone();
                        decode!(baseline, $format, &data, w, h, padding, &mut before);
                        decode!(etc_decode, $format, &data, w, h, padding, &mut after);
                        assert_eq!(before, after, "{} {w}x{h} +{padding}", stringify!($format));
                        assert_eq!(after[size..], [0x55; 16]);
                    }};
                }
                compare!(Rgb8);
                compare!(Rgb8A1);
                compare!(Rgba8);
                compare!(R11);
                compare!(R11Signed);
                compare!(Rg11);
                compare!(Rg11Signed);
            }
        }
    }
}

fn compare(label: &str, before: impl Fn(&mut [u8]), after: impl Fn(&mut [u8])) {
    let mut a = vec![0; 1024 * 1024 * 4];
    let mut b = a.clone();
    before(&mut a);
    after(&mut b);
    assert!(a == b, "mismatch for {label}");
    let time = |decoder: &dyn Fn(&mut [u8]), dst: &mut [u8]| {
        let start = Instant::now();
        decoder(black_box(dst));
        black_box(dst);
        start.elapsed().as_secs_f64() * 1000.0
    };
    let mut old = [0.0; 15];
    let mut new = old;
    for i in 0..old.len() {
        if i % 2 == 0 {
            old[i] = time(&before, &mut a);
            new[i] = time(&after, &mut b);
        } else {
            new[i] = time(&after, &mut b);
            old[i] = time(&before, &mut a);
        }
    }
    old.sort_by(f64::total_cmp);
    new.sort_by(f64::total_cmp);
    println!(
        "{label:16} {:7.3} -> {:7.3} ms  {:.2}x",
        old[7],
        new[7],
        old[7] / new[7]
    );
}

fn main() {
    let n = 1024usize;
    let random = synthetic(n * n);
    let flat = vec![0; n * n];
    println!("Single-thread decode, 1024x1024, median of 15 alternating pairs, original -> patched");
    for (kind, data) in [("random", &random), ("flat", &flat)] {
        macro_rules! measure {
            ($format:ident) => {
                compare(
                    &format!("{} {kind}", stringify!($format)),
                    |dst| decode!(baseline, $format, data, n, n, 0, dst),
                    |dst| decode!(etc_decode, $format, data, n, n, 0, dst),
                );
            };
        }
        measure!(Rgb8);
        measure!(Rgb8A1);
        measure!(Rgba8);
    }
}
