// Compiles the exact unmodified legacy C++ fallback path of nativeMultiplicativeBits
// without FPGA_HAS_RUST_KERNEL so M0 benchmarks compare legacy C++ vs Rust bit-for-bit.

#undef FPGA_HAS_RUST_KERNEL
#include "analysis/native_multiplicative_bits.h"

namespace fpga::bench {

std::optional<std::vector<std::int64_t>> legacyNativeMultiplicativeBits(
    const std::vector<std::int64_t>& left,
    const std::vector<std::int64_t>& right,
    char operation,
    bool sign) {
    return fpga::analysis::detail::nativeMultiplicativeBits(left, right, operation, sign);
}

} // namespace fpga::bench
