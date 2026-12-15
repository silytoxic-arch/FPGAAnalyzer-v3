// Standalone Pure-Rust Bit-Vector Microbenchmark (timed strictly inside Rust).
// Compiled externally with `rustc -O` using unmodified `rust/crates/fpga_bits/src/lib.rs`
// so zero product Rust crate files are modified during M0.

#[path = "../rust/crates/fpga_bits/src/lib.rs"]
mod fpga_bits;

use std::env;
use std::fs::File;
use std::io::Write;
use std::time::Instant;

struct Mt64 {
    mt: [u64; 312],
    idx: usize,
}

impl Mt64 {
    fn new(seed: u64) -> Self {
        let mut mt = [0u64; 312];
        mt[0] = seed;
        for i in 1..312 {
            mt[i] = 6364136223846793005u64
                .wrapping_mul(mt[i - 1] ^ (mt[i - 1] >> 62))
                .wrapping_add(i as u64);
        }
        Self { mt, idx: 312 }
    }
    fn next_u64(&mut self) -> u64 {
        const NN: usize = 312;
        const MM: usize = 156;
        const MATRIX_A: u64 = 0xB5026F5AA96619E9;
        const UM: u64 = 0xFFFFFFFF80000000;
        const LM: u64 = 0x7FFFFFFF;
        if self.idx >= NN {
            for i in 0..(NN - MM) {
                let x = (self.mt[i] & UM) | (self.mt[i + 1] & LM);
                self.mt[i] = self.mt[i + MM] ^ (x >> 1) ^ if (x & 1) != 0 { MATRIX_A } else { 0 };
            }
            for i in (NN - MM)..(NN - 1) {
                let x = (self.mt[i] & UM) | (self.mt[i + 1] & LM);
                self.mt[i] = self.mt[i + MM - NN] ^ (x >> 1) ^ if (x & 1) != 0 { MATRIX_A } else { 0 };
            }
            let x = (self.mt[NN - 1] & UM) | (self.mt[0] & LM);
            self.mt[NN - 1] = self.mt[MM - 1] ^ (x >> 1) ^ if (x & 1) != 0 { MATRIX_A } else { 0 };
            self.idx = 0;
        }
        let mut x = self.mt[self.idx];
        self.idx += 1;
        x ^= (x >> 29) & 0x5555555555555555;
        x ^= (x << 17) & 0x71D67FFFEDA60000;
        x ^= (x << 37) & 0xFFF7EEE000000000;
        x ^= x >> 43;
        x
    }
}

fn fnv1a64(bytes: &[u8], seed: u64) -> u64 {
    let mut h = seed;
    for &b in bytes {
        h ^= b as u64;
        h = h.wrapping_mul(1099511628211u64);
    }
    h
}

fn gen_operands(width: usize, pattern: &str, rng: &mut Mt64) -> (Vec<u8>, Vec<u8>) {
    let mut lhs = vec![0u8; width];
    let mut rhs = vec![0u8; width];
    match pattern {
        "sparse" => {
            lhs[0] = 1;
            lhs[width / 3] = 1;
            lhs[(2 * width) / 3] = 1;
            lhs[width - 1] = 1;
            rhs[1] = 1;
            rhs[width / 2] = 1;
            rhs[width - 2] = 1;
        }
        "dense" => {
            lhs.fill(1);
            rhs.fill(1);
        }
        _ => {
            for i in 0..width {
                lhs[i] = (rng.next_u64() & 1) as u8;
                rhs[i] = (rng.next_u64() & 1) as u8;
            }
        }
    }
    (lhs, rhs)
}

fn median(mut v: Vec<f64>) -> f64 {
    v.sort_by(|a, b| a.partial_cmp(b).unwrap());
    let n = v.len();
    if n % 2 == 1 { v[n / 2] } else { 0.5 * (v[n / 2 - 1] + v[n / 2]) }
}

fn p95(mut v: Vec<f64>) -> f64 {
    v.sort_by(|a, b| a.partial_cmp(b).unwrap());
    let idx = ((0.95 * (v.len() - 1) as f64) + 0.5) as usize;
    v[idx.min(v.len() - 1)]
}

fn main() {
    let args: Vec<String> = env::args().collect();
    let mut seed: u64 = 20261211;
    let mut warmup: usize = 2;
    let mut samples: usize = 20;
    let mut out_path = String::new();
    let mut i = 1;
    while i < args.len() {
        if args[i] == "--seed" && i + 1 < args.len() { seed = args[i + 1].parse().unwrap(); i += 2; }
        else if args[i] == "--warmup" && i + 1 < args.len() { warmup = args[i + 1].parse().unwrap(); i += 2; }
        else if args[i] == "--samples" && i + 1 < args.len() { samples = args[i + 1].parse().unwrap(); i += 2; }
        else if args[i] == "--out-jsonl" && i + 1 < args.len() { out_path = args[i + 1].clone(); i += 2; }
        else { i += 1; }
    }

    let mut out_file = if out_path.is_empty() { None } else { Some(File::create(&out_path).unwrap()) };
    let widths = [64usize, 128, 129, 512, 4096];
    let patterns = ["sparse", "dense", "random"];
    let mut rng = Mt64::new(seed);
    let mut sink: u64 = 0;

    for &width in &widths {
        let inner = if width <= 129 { 2000usize } else if width <= 512 { 200 } else { 20 };
        for &pat in &patterns {
            let (lhs, rhs) = gen_operands(width, pat, &mut rng);
            let in_digest = fnv1a64(&rhs, fnv1a64(&lhs, 14695981039346656037u64));
            let mut out = vec![0u8; width];
            assert!(fpga_bits::eval_multiplicative_bits_into(&lhs, &rhs, b'*', false, &mut out));
            let out_digest = fnv1a64(&out, 14695981039346656037u64);

            for _ in 0..warmup {
                for _ in 0..inner {
                    fpga_bits::eval_multiplicative_bits_into(&lhs, &rhs, b'*', false, &mut out);
                    sink = sink.wrapping_add(std::hint::black_box(out[0]) as u64);
                }
            }
            let mut us_list = Vec::with_capacity(samples);
            for _ in 0..samples {
                let t0 = Instant::now();
                for _ in 0..inner {
                    fpga_bits::eval_multiplicative_bits_into(&lhs, &rhs, b'*', false, &mut out);
                    sink = sink.wrapping_add(std::hint::black_box(out[0]) as u64);
                }
                let us = t0.elapsed().as_secs_f64() * 1_000_000.0 / (inner as f64);
                us_list.push(us);
            }
            let med = median(us_list.clone());
            let p95v = p95(us_list.clone());
            let minv = us_list.iter().cloned().fold(f64::INFINITY, f64::min);
            let maxv = us_list.iter().cloned().fold(f64::NEG_INFINITY, f64::max);
            let samples_str = us_list.iter().map(|v| format!("{:.4}", v)).collect::<Vec<_>>().join(",");
            let line = format!(
                "{{\"width\":{},\"pattern\":\"{}\",\"seed\":{},\"warmup\":{},\"samples\":{},\"input_digest\":\"{:016x}\",\"output_digest\":\"{:016x}\",\"pure_rust_median_us\":{:.4},\"pure_rust_p95_us\":{:.4},\"pure_rust_min_us\":{:.4},\"pure_rust_max_us\":{:.4},\"pure_rust_samples_us\":[{}]}}",
                width, pat, seed, warmup, samples, in_digest, out_digest, med, p95v, minv, maxv, samples_str
            );
            println!("{}", line);
            if let Some(f) = out_file.as_mut() {
                writeln!(f, "{}", line).unwrap();
            }
        }
    }
    std::hint::black_box(sink);
}
