#pragma once

#include <algorithm>
#include <optional>
#include <string_view>

namespace fpga::analysis {

enum class VerilogNamingSubject { Parameter, Localparam, WireLike, Unsupported };

struct VerilogNamingPolicy {
    bool checkParameterUppercase{true};   // native byte +0x159
    bool checkWireNames{true};            // native byte +0x15a
    bool requireWireAllLowercase{false};  // native byte +0x158
};

[[nodiscard]] inline std::optional<bool>
checkVerilogNamingStyle(std::string_view name, VerilogNamingSubject subject,
                        VerilogNamingPolicy policy = {}) {
    if (subject == VerilogNamingSubject::Unsupported) return std::nullopt;
    if (name.empty()) return false; // the native run skips empty normalized names
    const auto upper = [](char value) { return value >= 'A' && value <= 'Z'; };
    const auto lower = [](char value) { return value >= 'a' && value <= 'z'; };
    if (subject == VerilogNamingSubject::Parameter || subject == VerilogNamingSubject::Localparam)
        return policy.checkParameterUppercase && std::any_of(name.begin(), name.end(), lower);
    if (!policy.checkWireNames) return false;
    if (policy.requireWireAllLowercase) return std::any_of(name.begin(), name.end(), upper);
    return (!upper(name.front()) && !lower(name.front())) ||
        std::any_of(name.begin() + 1, name.end(), upper);
}

} // namespace fpga::analysis
