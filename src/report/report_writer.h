#pragma once

#include "analysis/analyzer.h"

#include <iosfwd>
#include <string>

namespace fpga::report {

void writeText(const analysis::AnalysisResult& result, std::ostream& output);
void writeJson(const analysis::AnalysisResult& result, std::ostream& output);
[[nodiscard]] std::string renderJson(const analysis::AnalysisResult& result);
void writeSarif(const analysis::AnalysisResult& result, std::ostream& output);
void writeHtml(const analysis::AnalysisResult& result, std::ostream& output);
void writeLineStatisticsCsv(const analysis::AnalysisResult& result, std::ostream& output);

// Renders a self-contained vector SVG state-transition diagram for an FSM.
[[nodiscard]] std::string renderFsmSvg(const analysis::FsmDiagramSummary& fsm,
                                       bool dark = false,
                                       bool showConditions = true);

// Renders a self-contained top-down layered SVG hierarchy topology graph of design units.
[[nodiscard]] std::string renderHierarchySvg(const analysis::AnalysisResult& result, bool dark = false);

// Renders an elaborated whitebox/blackbox design hierarchy XML document (`hierarchy.xml`).
[[nodiscard]] std::string renderHierarchyXml(const analysis::AnalysisResult& result);

} // namespace fpga::report
