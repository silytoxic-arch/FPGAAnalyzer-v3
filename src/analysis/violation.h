#pragma once

#include "core/source.h"

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>

namespace fpga::analysis {

enum class Severity { Critical, Error, Warning, Suggestion, Info };

// Internal analysis provenance; it is deliberately absent from report schemas.
// Distinct parsed occurrences can share one displayed macro/include location.
struct DiagnosticIdentity {
    std::size_t inputOrdinal{};
    std::string producer;
    std::size_t occurrence{};
    core::SourceLocation parsedLocation;
    bool mappedWithoutExactToken{false};
    friend bool operator==(const DiagnosticIdentity&,const DiagnosticIdentity&)=default;
};

struct Violation {
    std::string ruleId;
    Severity severity{Severity::Warning};
    std::string message;
    std::string description;
    std::string recommendation;
    std::filesystem::path file;
    std::size_t line{1};
    std::size_t column{1};
    std::optional<std::string> module;
    std::optional<std::string> signal;
    std::optional<DiagnosticIdentity> identity{};
};

} // namespace fpga::analysis
