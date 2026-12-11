#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace fpga::analysis {

struct VerilogNameLengthPolicy { int minimum{2}, maximum{32}; };

[[nodiscard]] inline std::optional<bool> checkVerilogNameLength(
    std::string_view normalizedName, VerilogNameLengthPolicy policy = {}) {
    if (normalizedName.empty()) return false;
    const auto nativeUnsigned = [](int value) {
        return static_cast<std::uint64_t>(static_cast<std::int64_t>(value));
    };
    const auto length = static_cast<std::uint64_t>(normalizedName.size());
    return length < nativeUnsigned(policy.minimum) ||
        length > nativeUnsigned(policy.maximum);
}
} // namespace fpga::analysis
