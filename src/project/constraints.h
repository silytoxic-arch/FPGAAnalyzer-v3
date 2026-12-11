#pragma once

#include <cstddef>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace fpga::project {

struct ClockConstraint {
    std::string name;        // logical clock name (e.g. -name sys_clk or target name)
    std::string target;      // port/pin/net target (e.g. clk_50m)
    double periodNs{0.0};
    bool isGenerated{false};
    std::string masterClock; // parent clock or source net for create_generated_clock
    bool addFlag{false};
    std::filesystem::path file;
    std::size_t line{0};
};

struct AsyncClockGroupSet {
    std::vector<std::set<std::string>> groups; // each group contains lowercased clock/target names
    std::filesystem::path file;
    std::size_t line{0};
};

struct FalsePathClockPair {
    std::string fromClock; // lowercased
    std::string toClock;   // lowercased
    std::filesystem::path file;
    std::size_t line{0};
};

struct ConstraintConflict {
    std::string message;
    std::filesystem::path file;
    std::size_t line{0};
};

// Parsed timing constraint model from Vivado .xdc, Quartus/Synopsys .sdc, or legacy .ucf files.
struct ConstraintModel {
    std::vector<std::filesystem::path> loadedFiles;
    std::vector<ClockConstraint> clocks;
    std::vector<AsyncClockGroupSet> asyncGroups;
    std::vector<FalsePathClockPair> falsePaths;
    std::vector<ConstraintConflict> conflicts;
    std::vector<std::string> errors;

    // Canonical lookup maps (lowercased clock/target name -> root master clock name).
    std::map<std::string, std::string> rootClockByKey;
    std::set<std::string> constrainedClockKeys;

    [[nodiscard]] bool empty() const noexcept { return loadedFiles.empty(); }

    // True when clkA and clkB are proven synchronous (same clock, same derived root via
    // create_generated_clock, or explicitly grouped together without being separated by
    // set_clock_groups -asynchronous).
    [[nodiscard]] bool areClocksSynchronous(std::string_view clkA, std::string_view clkB) const;

    // True when clkA and clkB are explicitly declared asynchronous by set_clock_groups.
    [[nodiscard]] bool areClocksExplicitlyAsync(std::string_view clkA, std::string_view clkB) const;

    // True when a set_false_path covers clkA -> clkB.
    [[nodiscard]] bool isExplicitFalsePath(std::string_view clkA, std::string_view clkB) const;

    // True when clkName (or its matching port/net target) has a period constraint.
    [[nodiscard]] bool hasPeriodConstraint(std::string_view clkName) const;
};

[[nodiscard]] ConstraintModel parseConstraintText(
    const std::filesystem::path& path, std::string_view text);

[[nodiscard]] ConstraintModel loadConstraintFiles(
    const std::vector<std::filesystem::path>& paths);

void mergeConstraintModel(ConstraintModel& dst, ConstraintModel src);

} // namespace fpga::project
