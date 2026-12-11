#pragma once

#include "analysis/verilog_naming_shape.h"

namespace fpga::analysis {

[[nodiscard]] inline std::optional<bool> checkVerilogPowerName(
    std::string_view name, VerilogNamingShapeSubject subject) {
    if (subject == VerilogNamingShapeSubject::Unsupported ||
        subject == VerilogNamingShapeSubject::Function) return std::nullopt;
    std::string ascii;
    for (unsigned char c : name) {
        if (c >= 128) return std::nullopt; // Native tolower locale unestablished.
        ascii += static_cast<char>(c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c);
    }
    return ascii == "vdd" || ascii == "vss" || ascii == "vcc" ||
           ascii == "gnd" || ascii == "vref";
}
} // namespace fpga::analysis
