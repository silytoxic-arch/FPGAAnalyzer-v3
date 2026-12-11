#pragma once
namespace fpga::analysis {
struct AnalysisResult;
struct AnalysisOptions;
// Resolve one complete parsed project before converting report origins.
// Uses the same binding and inferred-root semantics as core analysis.
void analyzeProjectStructure(AnalysisResult& result,const AnalysisOptions& options);
}
