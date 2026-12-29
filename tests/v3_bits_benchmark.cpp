// M0 Multi-width Bit-Vector Microbenchmark (64, 128, 129, 512, 4096 bits; sparse/dense/random).
// Measures legacy C++, C++ + FFI conversion path (nativeMultiplicativeBits), and direct packed-u8 FFI.
// Built ONLY when -DFPGA_BUILD_BENCHMARKS=ON; never installed or packaged.

#include "analysis/native_multiplicative_bits.h"
#if defined(FPGA_HAS_RUST_KERNEL)
#include "rust_bridge/fpga_rust_ffi.h"
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <vector>

namespace fpga::bench {
std::optional<std::vector<std::int64_t>> legacyNativeMultiplicativeBits(
    const std::vector<std::int64_t>& left,
    const std::vector<std::int64_t>& right,
    char operation,
    bool sign);
}

namespace {

using Clock = std::chrono::steady_clock;

std::uint64_t fnv1a64(const std::vector<std::int64_t>& v, std::uint64_t seed = 14695981039346656037ULL) {
    std::uint64_t h = seed;
    for (auto x : v) {
        h ^= static_cast<std::uint64_t>(x & 0xff);
        h *= 1099511628211ULL;
    }
    return h;
}

std::string hex64(std::uint64_t v) {
    std::ostringstream ss;
    ss << std::hex << std::setfill('0') << std::setw(16) << v;
    return ss.str();
}

void generateOperands(std::size_t width, const std::string& pattern, std::mt19937_64& rng,
                      std::vector<std::int64_t>& lhs, std::vector<std::int64_t>& rhs) {
    lhs.assign(width, 0);
    rhs.assign(width, 0);
    if (pattern == "sparse") {
        // Exactly 4 set bits spread across the operand
        lhs[0] = 1;
        lhs[width / 3] = 1;
        lhs[(2 * width) / 3] = 1;
        lhs[width - 1] = 1;
        rhs[1] = 1;
        rhs[width / 2] = 1;
        rhs[width - 2] = 1;
    } else if (pattern == "dense") {
        // All 1s (maximum popcount, worst case for bit-by-bit loops)
        std::fill(lhs.begin(), lhs.end(), 1);
        std::fill(rhs.begin(), rhs.end(), 1);
    } else {
        // Uniform ~50% random 0/1 bits
        for (std::size_t i = 0; i < width; ++i) {
            lhs[i] = static_cast<std::int64_t>(rng() & 1ULL);
            rhs[i] = static_cast<std::int64_t>(rng() & 1ULL);
        }
    }
}

double median(std::vector<double> v) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const std::size_t n = v.size();
    return (n % 2 == 1) ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

double p95(std::vector<double> v) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const std::size_t idx = std::min(v.size() - 1, static_cast<std::size_t>(0.95 * static_cast<double>(v.size() - 1) + 0.5));
    return v[idx];
}

} // namespace

int main(int argc, char** argv) {
    std::uint64_t seed = 20261211ULL;
    int warmup = 2;
    int samples = 20;
    std::string outJsonl;
    for (int i = 1; i < argc; ++i) {
        const std::string a(argv[i]);
        if (a == "--seed" && i + 1 < argc) seed = std::stoull(argv[++i]);
        else if (a == "--warmup" && i + 1 < argc) warmup = std::stoi(argv[++i]);
        else if (a == "--samples" && i + 1 < argc) samples = std::stoi(argv[++i]);
        else if (a == "--out-jsonl" && i + 1 < argc) outJsonl = argv[++i];
    }

    const std::vector<std::size_t> widths{64, 128, 129, 512, 4096};
    const std::vector<std::string> patterns{"sparse", "dense", "random"};

    std::ofstream jf;
    if (!outJsonl.empty()) jf.open(outJsonl, std::ios::binary | std::ios::trunc);

    volatile std::int64_t sink = 0;
    std::mt19937_64 rng(seed);
    bool allExact = true;

    for (const auto width : widths) {
        // Choose inner loop count so each sample takes enough microseconds to avoid timer quantization
        const int innerIters = (width <= 129) ? 2000 : (width <= 512 ? 200 : 20);
        for (const auto& pattern : patterns) {
            std::vector<std::int64_t> lhs, rhs;
            generateOperands(width, pattern, rng, lhs, rhs);
            const std::uint64_t inDigest = fnv1a64(rhs, fnv1a64(lhs));

            const auto refOut = fpga::bench::legacyNativeMultiplicativeBits(lhs, rhs, '*', false);
            const auto rustCppOut = fpga::analysis::detail::nativeMultiplicativeBits(lhs, rhs, '*', false);
            bool bitExact = refOut.has_value() && rustCppOut.has_value() && (*refOut == *rustCppOut);

#if defined(FPGA_HAS_RUST_KERNEL)
            std::array<std::uint8_t, 4096> lhsU8{}, rhsU8{}, outU8{};
            for (std::size_t k = 0; k < width; ++k) {
                lhsU8[k] = static_cast<std::uint8_t>(lhs[k]);
                rhsU8[k] = static_cast<std::uint8_t>(rhs[k]);
            }
            const int okFfi = fpga_rust_eval_mul_bits(lhsU8.data(), rhsU8.data(), width, '*', 0, outU8.data());
            if (!okFfi) bitExact = false;
            else if (refOut) {
                for (std::size_t k = 0; k < width; ++k) {
                    if (static_cast<std::int64_t>(outU8[k]) != (*refOut)[k]) bitExact = false;
                }
            }
#endif
            if (!bitExact) allExact = false;

            const std::uint64_t outDigest = refOut ? fnv1a64(*refOut) : 0ULL;

            auto measureUsPerOp = [&](auto fn) -> std::vector<double> {
                for (int w = 0; w < warmup; ++w) {
                    for (int it = 0; it < innerIters; ++it) fn();
                }
                std::vector<double> usList;
                usList.reserve(static_cast<std::size_t>(samples));
                for (int s = 0; s < samples; ++s) {
                    const auto t0 = Clock::now();
                    for (int it = 0; it < innerIters; ++it) fn();
                    const auto t1 = Clock::now();
                    const double totalUs = std::chrono::duration<double, std::micro>(t1 - t0).count();
                    usList.push_back(totalUs / static_cast<double>(innerIters));
                }
                return usList;
            };

            const auto legacySamples = measureUsPerOp([&]() {
                auto r = fpga::bench::legacyNativeMultiplicativeBits(lhs, rhs, '*', false);
                if (r && !r->empty()) sink += (*r)[0];
            });
            const auto cppFfiSamples = measureUsPerOp([&]() {
                auto r = fpga::analysis::detail::nativeMultiplicativeBits(lhs, rhs, '*', false);
                if (r && !r->empty()) sink += (*r)[0];
            });
#if defined(FPGA_HAS_RUST_KERNEL)
            const auto packedFfiSamples = measureUsPerOp([&]() {
                std::array<std::uint8_t, 4096> tmpOut{};
                if (fpga_rust_eval_mul_bits(lhsU8.data(), rhsU8.data(), width, '*', 0, tmpOut.data())) {
                    sink += tmpOut[0];
                }
            });
#else
            std::vector<double> packedFfiSamples;
#endif
            const double legMed = median(legacySamples);
            const double cppMed = median(cppFfiSamples);
            const double ffiMed = packedFfiSamples.empty() ? -1.0 : median(packedFfiSamples);
            const double speedupCpp = (cppMed > 0.0) ? (legMed / cppMed) : 0.0;
            const double speedupFfi = (ffiMed > 0.0) ? (legMed / ffiMed) : 0.0;
            auto vecJson = [](const std::vector<double>& v) {
                std::ostringstream s;
                s << std::fixed << std::setprecision(4) << "[";
                for (std::size_t i = 0; i < v.size(); ++i) {
                    if (i > 0) s << ",";
                    s << v[i];
                }
                s << "]";
                return s.str();
            };

            std::ostringstream line;
            line << std::fixed << std::setprecision(4)
                 << "{\"width\":" << width
                 << ",\"pattern\":\"" << pattern << "\""
                 << ",\"op\":\"*\",\"signed\":false"
                 << ",\"seed\":" << seed
                 << ",\"warmup\":" << warmup
                 << ",\"inner_iters\":" << innerIters
                 << ",\"samples\":" << samples
                 << ",\"input_digest\":\"" << hex64(inDigest) << "\""
                 << ",\"output_digest\":\"" << hex64(outDigest) << "\""
                 << ",\"bit_exact\":" << (bitExact ? "true" : "false")
                 << ",\"legacy_cpp_median_us\":" << legMed
                 << ",\"legacy_cpp_p95_us\":" << p95(legacySamples)
                 << ",\"legacy_cpp_min_us\":" << *std::min_element(legacySamples.begin(), legacySamples.end())
                 << ",\"legacy_cpp_max_us\":" << *std::max_element(legacySamples.begin(), legacySamples.end())
                 << ",\"legacy_cpp_samples_us\":" << vecJson(legacySamples)
                 << ",\"cpp_ffi_rust_median_us\":" << cppMed
                 << ",\"cpp_ffi_rust_p95_us\":" << p95(cppFfiSamples)
                 << ",\"cpp_ffi_rust_min_us\":" << *std::min_element(cppFfiSamples.begin(), cppFfiSamples.end())
                 << ",\"cpp_ffi_rust_max_us\":" << *std::max_element(cppFfiSamples.begin(), cppFfiSamples.end())
                 << ",\"cpp_ffi_rust_samples_us\":" << vecJson(cppFfiSamples)
                 << ",\"packed_ffi_rust_median_us\":" << ffiMed
                 << ",\"packed_ffi_rust_p95_us\":" << (packedFfiSamples.empty() ? -1.0 : p95(packedFfiSamples))
                 << ",\"packed_ffi_rust_samples_us\":" << vecJson(packedFfiSamples)
                 << ",\"speedup_cpp_ffi\":" << speedupCpp
                 << ",\"speedup_packed_ffi\":" << speedupFfi
                 << "}";
            std::cout << line.str() << "\n";
            if (jf) jf << line.str() << "\n";
        }
    }
    static_cast<void>(sink);
    return allExact ? 0 : 1;
}
