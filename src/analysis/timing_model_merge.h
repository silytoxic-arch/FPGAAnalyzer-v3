#pragma once
namespace fpga::parser { struct UnitTimingInfo; }
namespace fpga::analysis {
struct AnalysisResult;
// Merge in parsed coordinates, before any report-origin conversion.
void mergeTimingInfo(AnalysisResult& result,parser::UnitTimingInfo timing);
}
