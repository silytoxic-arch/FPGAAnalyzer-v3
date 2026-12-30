#include "analysis/analyzer.h"
#include "analysis/analysis_cache.h"
#include "analysis/comment_filter.h"
#include "analysis/rtl_ir.h"
#include "analysis/timing_model_merge.h"
#include "analysis/structure_model.h"
#include "analysis/rule_catalog.h"
#include "analysis/standard_evaluator.h"
#include "analysis/standard_profiles.h"
#include "analysis/yosys_backend.h"
#include "project/constraints.h"
#include "parser/frontend_preprocessor.h"
#include "parser/frontend_source_view.h"
#include "core/platform_path.h"
#include "core/source_text.h"
#include <array>
#include "parser/preprocessor.h"
#include "parser/semantic_analyzer.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <sstream>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace fpga::analysis {
namespace {

struct Line {
    std::string text;
    std::size_t number;
};

std::string lower(std::string value) {
    std::ranges::transform(value, value.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

bool equalInsensitive(std::string_view left, std::string_view right) {
    if (left.size() != right.size()) return false;
    for (std::size_t i = 0; i < left.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(left[i])) !=
            std::tolower(static_cast<unsigned char>(right[i]))) {
            return false;
        }
    }
    return true;
}

bool wildcardMatch(std::string_view pattern, std::string_view value) {
    std::size_t patternIndex = 0;
    std::size_t valueIndex = 0;
    std::size_t star = std::string_view::npos;
    std::size_t retry = 0;
    while (valueIndex < value.size()) {
        if (patternIndex < pattern.size() &&
            (pattern[patternIndex] == '?' || pattern[patternIndex] == value[valueIndex])) {
            ++patternIndex;
            ++valueIndex;
        } else if (patternIndex < pattern.size() && pattern[patternIndex] == '*') {
            star = patternIndex++;
            retry = valueIndex;
        } else if (star != std::string_view::npos) {
            patternIndex = star + 1;
            valueIndex = ++retry;
        } else {
            return false;
        }
    }
    while (patternIndex < pattern.size() && pattern[patternIndex] == '*') ++patternIndex;
    return patternIndex == pattern.size();
}

bool matchesExclude(const std::filesystem::path& path, const AnalysisOptions& options) {
    const auto generic = core::pathToGenericUtf8(path.lexically_normal());
    const auto filename = core::pathToGenericUtf8(path.filename());
    for (const auto& pattern : options.excludePatterns) {
        if (wildcardMatch(pattern, generic) || wildcardMatch(pattern, filename)) return true;
    }
    return false;
}

std::vector<Line> splitLines(const std::string& content) {
    std::vector<Line> lines;
    std::istringstream stream(content);
    std::string line;
    std::size_t number = 1;
    while (std::getline(stream, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        lines.push_back({std::move(line), number++});
    }
    if (lines.empty() && !content.empty()) {
        lines.push_back({content, 1});
    }
    return lines;
}

void addViolation(AnalysisResult& result, std::string rule, Severity severity,
                  std::string message, std::string description, std::string recommendation,
                  const std::filesystem::path& file, std::size_t line, std::size_t column,
                  std::optional<std::string> unit = std::nullopt,
                  std::optional<std::string> signal = std::nullopt) {
    result.violations.push_back({std::move(rule), severity, std::move(message),
        std::move(description), std::move(recommendation), file, line, column,
        std::move(unit), std::move(signal)});
}

bool directiveMatches(const std::string& line, std::string_view directive,
                      std::string_view rule) {
    const auto directivePosition = line.find(directive);
    if (directivePosition == std::string::npos) return false;
    const auto slash = line.find("//");
    const auto dash = line.find("--");
    const auto block = line.find("/*");
    const auto commentBefore = [&](std::size_t position) {
        return position != std::string::npos && position < directivePosition;
    };
    if (!commentBefore(slash) && !commentBefore(dash) && !commentBefore(block)) return false;
    auto values = line.substr(directivePosition + directive.size());
    std::ranges::replace(values, ',', ' ');
    std::istringstream parser(values);
    std::string value;
    while (parser >> value) {
        if (equalInsensitive(value, "all") || equalInsensitive(value, rule)) return true;
    }
    return false;
}

bool globallyDisabled(std::string_view rule, const AnalysisOptions& options) {
    return std::ranges::any_of(options.disabledRules, [&](const std::string& disabled) {
        return equalInsensitive(disabled, "all") || equalInsensitive(disabled, rule);
    });
}

void applySeverityOverrides(AnalysisResult& result, const AnalysisOptions& options) {
    for (const auto& override : options.severityOverrides) {
        for (auto& violation : result.violations) {
            if (equalInsensitive(violation.ruleId, override.ruleId)) {
                violation.severity = override.severity;
            }
        }
    }
}

void filterViolations(AnalysisResult& result, std::span<const core::SourceFile* const> sources,
                      const AnalysisOptions& options) {
    // Splitting a large generated netlist once per diagnostic made waiver
    // filtering proportional to source-size * findings. Cache within this
    // call only, using the proven source text and existing waiver rules.
    struct WaiverSource {
        std::vector<Line> lines;
        std::vector<std::size_t> fileDirectiveLines;
    };
    std::unordered_map<std::string, const core::SourceFile*> sourceByNormPath;
    sourceByNormPath.reserve(sources.size() * 2 + 1);
    for (const auto* candidate : sources) {
        sourceByNormPath.emplace(core::pathToGenericUtf8(candidate->path().lexically_normal()), candidate);
    }
    std::unordered_map<const core::SourceFile*, WaiverSource> waiverSources;
    std::unordered_map<std::filesystem::path::string_type, const core::SourceFile*> nativeLookupCache;
    nativeLookupCache.reserve(sources.size() * 2 + 16);
    const auto suppressed = [&](const Violation& violation) {
        if (globallyDisabled(violation.ruleId, options)) return true;
        const core::SourceFile* matched = nullptr;
        const auto& nativeFile = violation.file.native();
        if (const auto nit = nativeLookupCache.find(nativeFile); nit != nativeLookupCache.end()) {
            matched = nit->second;
        } else {
            const auto it = sourceByNormPath.find(core::pathToGenericUtf8(violation.file.lexically_normal()));
            matched = (it == sourceByNormPath.end()) ? nullptr : it->second;
            nativeLookupCache.emplace(nativeFile, matched);
        }
        if (!matched) return false;
        auto cached = waiverSources.find(matched);
        if (cached == waiverSources.end()) {
            WaiverSource entry;
            entry.lines = splitLines(matched->content());
            for (std::size_t i = 0; i < entry.lines.size(); ++i)
                if (entry.lines[i].text.find("fpga-lint-disable-file") != std::string::npos)
                    entry.fileDirectiveLines.push_back(i);
            cached = waiverSources.emplace(matched, std::move(entry)).first;
        }
        const auto& lines = cached->second.lines;
        if (std::ranges::any_of(cached->second.fileDirectiveLines, [&](std::size_t line) {
                return directiveMatches(lines[line].text, "fpga-lint-disable-file", violation.ruleId);
            })) return true;
        if (violation.line > 0 && violation.line <= lines.size() &&
            directiveMatches(lines[violation.line - 1].text, "fpga-lint-disable-line", violation.ruleId)) {
            return true;
        }
        return violation.line > 1 && violation.line - 1 <= lines.size() &&
               directiveMatches(lines[violation.line - 2].text,
                                "fpga-lint-disable-next-line", violation.ruleId);
    };
    const auto before = result.violations.size();
    std::erase_if(result.violations, suppressed);
    result.suppressedViolations += before - result.violations.size();
}

// Match waivers against immutable consumed text. Ambiguous same-path snapshots
// cannot prove a suppression; never reread a potentially changed include file.
std::vector<const core::SourceFile*> waiverInputViews(std::span<const core::SourceFile> roots,
    std::span<const parser::FrontendPreprocessorResult* const> frontends) {
    std::map<std::filesystem::path,const core::SourceFile*> views;
    std::set<std::filesystem::path> ambiguous;
    const auto add=[&](const core::SourceFile& source) {
        const auto key=source.path().lexically_normal();
        if(ambiguous.contains(key)) return;
        const auto [found,inserted]=views.emplace(key,&source);
        if(!inserted && !core::sameLineEndingText(found->second->content(),source.content())) {
            views.erase(found);ambiguous.insert(key);
        }
    };
    for(const auto& root:roots) add(root);
    for(const auto* frontend:frontends) if(frontend) {
        for(const auto& source:frontend->includedSources) add(source);
        for(const auto& path:frontend->ambiguousInputFiles) {
            const auto key=path.lexically_normal();views.erase(key);ambiguous.insert(key);
        }
    }
    std::vector<const core::SourceFile*> result;
    for(const auto& [path,source]:views) {static_cast<void>(path);result.push_back(source);}
    return result;
}

void analyzeCommon(const core::SourceFile& source, const std::vector<Line>& lines,
                   AnalysisResult& result) {
    const bool vhdl = source.language() == core::HdlLanguage::Vhdl;
    const auto lineKinds = classifySourceLines(source);
    const auto strippedText = stripRtlCommentsPreservingLines(source.content(), vhdl);
    const auto strippedLines = splitLines(strippedText);
    for (std::size_t idx = 0; idx < lines.size(); ++idx) {
        const auto& line = lines[idx];
        const auto kind = idx < lineKinds.size() ? lineKinds[idx] : SourceLineKind::HasLiveCode;
        // Skip pure comment lines and commented-out RTL code blocks completely.
        if (kind == SourceLineKind::CommentedCodeOnly || kind == SourceLineKind::ProseCommentOnly) {
            continue;
        }
        if (!line.text.empty() && (line.text.back() == ' ' || line.text.back() == '\t')) {
            addViolation(result, "STYLE-001", Severity::Info, "Trailing whitespace",
                         "The line ends with whitespace, which creates noisy diffs.",
                         "Remove whitespace at the end of the line.", source.path(), line.number,
                         line.text.size());
        }
        const auto& codeText = idx < strippedLines.size() ? strippedLines[idx].text : line.text;
        if (codeText.size() > 120) {
            addViolation(result, "STYLE-002", Severity::Info, "Line exceeds 120 columns",
                         "Long HDL lines are harder to review and maintain.",
                         "Wrap the expression or declaration across multiple lines.",
                         source.path(), line.number, 121);
        }
    }
}

std::string unitKey(const parser::DesignUnitInfo& unit) {
    if (unit.kind == parser::DesignUnitKind::VhdlEntity) return "h:" + lower(unit.name);
    return "v:" + unit.name;
}

std::vector<std::string> targetKeys(const parser::DesignUnitInfo& parent,
                                    const parser::InstanceInfo& instance) {
    if (parent.kind == parser::DesignUnitKind::VhdlEntity) {
        return {"h:" + lower(instance.target), "v:" + instance.target};
    }
    return {"v:" + instance.target, "h:" + lower(instance.target)};
}

bool declaredBlackBox(const parser::DesignUnitInfo& parent,
                      const parser::InstanceInfo& instance,
                      const AnalysisOptions& options) {
    return std::ranges::any_of(options.blackBoxes, [&](const std::string& blackBox) {
        if (parent.kind == parser::DesignUnitKind::VhdlEntity) {
            return equalInsensitive(blackBox, instance.target);
        }
        return blackBox == instance.target;
    });
}

void analyzeTimingConsistency(AnalysisResult& result) {
    for (const auto& unit : result.structure) {
        std::unordered_map<std::string, bool> clockEdges;
        std::unordered_map<std::string, bool> reportedClocks;
        for (const auto& clock : unit.clocks) {
            const auto key = unit.kind == parser::DesignUnitKind::VhdlEntity ? lower(clock.signal) : clock.signal;
            const auto existing = clockEdges.find(key);
            if (existing == clockEdges.end()) {
                clockEdges.emplace(key, clock.risingEdge);
            } else if (existing->second != clock.risingEdge && !reportedClocks[key]) {
                const auto definition = findRule("RTL-MIXED-CLOCK-EDGE");
                addViolation(result, "RTL-MIXED-CLOCK-EDGE", definition->severity,
                    "Clock is used on both rising and falling edges: " + clock.signal,
                    std::string(definition->description), std::string(definition->recommendation),
                    clock.location.file, clock.location.line, clock.location.column,
                    unit.name, clock.signal);
                reportedClocks[key] = true;
            }
        }
        for (const auto& reset : unit.resets) {
            if (reset.synchronousObserved && reset.asynchronousObserved) {
                const auto definition = findRule("RTL-MIXED-RESET-MODE");
                addViolation(result, "RTL-MIXED-RESET-MODE", definition->severity,
                    "Reset is used synchronously and asynchronously: " + reset.signal,
                    std::string(definition->description), std::string(definition->recommendation),
                    reset.location.file, reset.location.line, reset.location.column,
                    unit.name, reset.signal);
            }
            if (reset.activeHighObserved && reset.activeLowObserved) {
                const auto definition = findRule("RTL-RESET-POLARITY-CONFLICT");
                addViolation(result, "RTL-RESET-POLARITY-CONFLICT", definition->severity,
                    "Reset has conflicting active levels: " + reset.signal,
                    std::string(definition->description), std::string(definition->recommendation),
                    reset.location.file, reset.location.line, reset.location.column,
                    unit.name, reset.signal);
            }
        }
    }
}

void analyzeMultipleClocksPerProcess(AnalysisResult& result) {
    for (const auto& unit : result.structure) {
        const auto canonical = [&](const std::string& name) {
            return unit.kind == parser::DesignUnitKind::VhdlEntity ? lower(name) : name;
        };
        for (const auto& process : unit.sequentialProcesses) {
            std::vector<const parser::ClockInfo*> distinctClocks;
            std::unordered_set<std::string> seen;
            for (const auto& clock : process.clockEvents) {
                if (seen.insert(canonical(clock.signal)).second) {
                    distinctClocks.push_back(&clock);
                }
            }
            if (distinctClocks.size() < 2) continue;
            std::string events;
            for (const auto* clock : distinctClocks) {
                if (!events.empty()) events += ", ";
                events += clock->signal + (clock->risingEdge ? " rising" : " falling");
            }
            const auto& conflict = *distinctClocks[1];
            const auto definition = findRule("RTL-MULTIPLE-CLOCKS-PER-PROCESS");
            addViolation(result, "RTL-MULTIPLE-CLOCKS-PER-PROCESS", definition->severity,
                "Sequential process uses multiple clock events: " + events,
                std::string(definition->description), std::string(definition->recommendation),
                conflict.location.file, conflict.location.line, conflict.location.column,
                unit.name, conflict.signal);
        }
    }
}

void analyzeUnusedAsynchronousResets(AnalysisResult& result) {
    for (const auto& unit : result.structure) {
        const auto canonical = [&](const std::string& name) {
            return unit.kind == parser::DesignUnitKind::VhdlEntity ? lower(name) : name;
        };
        for (const auto& process : unit.sequentialProcesses) {
            for (const auto& reset : process.resets) {
                if (!reset.asynchronous) continue;
                const auto key = canonical(reset.signal);
                const bool readInBody = std::ranges::any_of(process.reads,
                    [&](const std::string& signal) { return canonical(signal) == key; });
                if (readInBody) continue;
                const auto definition = findRule("RTL-UNUSED-ASYNC-RESET");
                addViolation(result, "RTL-UNUSED-ASYNC-RESET", definition->severity,
                    "Asynchronous reset is not read in the sequential process body: " +
                        reset.signal,
                    std::string(definition->description),
                    std::string(definition->recommendation),
                    reset.location.file, reset.location.line, reset.location.column,
                    unit.name, reset.signal);
            }
        }
    }
}

bool isGrayNamedSignal(std::string_view name) {
    const auto low = lower(std::string(name));
    return low.find("gray") != std::string::npos ||
           low.find("gry") != std::string::npos ||
           low.find("gptr") != std::string::npos;
}

int cdcStatusRank(std::string_view status) noexcept {
    if (status == "comb-in-cdc") return 6;
    if (status == "stage1-feedback") return 5;
    if (status == "multi-bit-skew-risk") return 4;
    if (status == "unsynchronized") return 3;
    if (status == "gray-synchronized") return 2;
    if (status == "synchronized") return 1;
    return 0;
}

void addOrMergeCdcCrossing(AnalysisResult& result, CdcCrossingSummary summary) {
    for (auto& existing : result.cdcCrossings) {
        if (existing.moduleName == summary.moduleName &&
            existing.sourceClock == summary.sourceClock &&
            existing.destinationClock == summary.destinationClock &&
            existing.signalName == summary.signalName) {
            const bool existingExempt = (existing.status == "synchronous-constraint" ||
                                         existing.status == "false-path");
            const bool incomingExempt = (summary.status == "synchronous-constraint" ||
                                         summary.status == "false-path");
            if (existingExempt) return;
            if (incomingExempt) {
                existing.status = std::move(summary.status);
                return;
            }
            if (cdcStatusRank(summary.status) > cdcStatusRank(existing.status)) {
                existing.status = std::move(summary.status);
            }
            return;
        }
    }
    result.cdcCrossings.push_back(std::move(summary));
}

std::pair<std::string, std::string> formatClockPairLabels(
    const std::string& srcClk, bool srcRising,
    const std::string& dstClk, bool dstRising) {
    if (srcClk == dstClk && srcRising != dstRising) {
        return {srcClk + (srcRising ? " (posedge)" : " (negedge)"),
                dstClk + (dstRising ? " (posedge)" : " (negedge)")};
    }
    return {srcClk, dstClk};
}

void analyzeDirectClockDomainCrossings(AnalysisResult& result,
                                       const project::ConstraintModel* constraints = nullptr) {
    for (auto& unit : result.structure) {
        unit.cdcSynchronizers.clear();
        const auto canonical = [&](const std::string& name) {
            return unit.kind == parser::DesignUnitKind::VhdlEntity ? lower(name) : name;
        };
        const auto domainKey = [&](const parser::SequentialProcessInfo& process) {
            return canonical(process.clock) + (process.risingEdge ? ":rising" : ":falling");
        };
        std::unordered_map<std::string, std::vector<const parser::SequentialProcessInfo*>> writers;
        std::unordered_map<std::string, std::string> displayNames;
        std::unordered_set<std::string> timingSignals;
        for (const auto& clock : unit.clocks) timingSignals.insert(canonical(clock.signal));
        for (const auto& reset : unit.resets) timingSignals.insert(canonical(reset.signal));
        for (const auto& process : unit.sequentialProcesses) {
            for (const auto& signal : process.writes) {
                const auto key = canonical(signal);
                if (timingSignals.contains(key)) continue;
                writers[key].push_back(&process);
                displayNames.try_emplace(key, signal);
            }
        }
        std::unordered_set<std::string> interfaceSignals;
        for (const auto& port : unit.ports) {
            interfaceSignals.insert(canonical(port.name));
        }
        std::unordered_set<std::string> scalarSignals;
        for (const auto& signal : unit.scalarSignals) {
            scalarSignals.insert(canonical(signal));
        }
        const auto indexedInDomain = [&](const std::string& signal,
                                         const std::string& domain) {
            return std::ranges::any_of(unit.sequentialProcesses,
                [&](const parser::SequentialProcessInfo& process) {
                    if (domainKey(process) != domain) return false;
                    return std::ranges::any_of(process.indexedSignals,
                        [&](const std::string& indexed) {
                            return canonical(indexed) == signal;
                        });
                });
        };
        const auto writtenOnlyInDomain = [&](const std::string& signal,
                                             const std::string& domain) {
            const auto found = writers.find(signal);
            return found != writers.end() && !found->second.empty() &&
                std::ranges::all_of(found->second, [&](const auto* writer) {
                    return domainKey(*writer) == domain;
                });
        };
        const auto hasComplexReadInDomain = [&](const std::string& signal,
                                                const std::string& domain) {
            return std::ranges::any_of(unit.sequentialProcesses,
                [&](const parser::SequentialProcessInfo& process) {
                    if (domainKey(process) != domain) return false;
                    return std::ranges::any_of(process.complexReads,
                        [&](const std::string& read) {
                            return canonical(read) == signal;
                        });
                });
        };
        const auto transferDestinations = [&](const std::string& signal,
                                              const std::string& domain) {
            std::set<std::string> destinations;
            for (const auto& process : unit.sequentialProcesses) {
                if (domainKey(process) != domain) continue;
                for (const auto& transfer : process.directTransfers) {
                    if (canonical(transfer.source) == signal) {
                        destinations.insert(canonical(transfer.destination));
                    }
                }
            }
            return destinations;
        };
        const auto recognizedSynchronizers = [&](const std::string& signal,
                                                 const std::string& domain) {
            std::vector<parser::CdcSynchronizerInfo> synchronizers;
            if (hasComplexReadInDomain(signal, domain)) return synchronizers;
            // First check standard Verilog shift-register 2-FF synchronizers:
            //   sync_ff <= {sync_ff[0], async_in};
            bool hasShiftSync = false;
            for (const auto& process : unit.sequentialProcesses) {
                if (domainKey(process) != domain) continue;
                for (const auto& sync : process.shiftSynchronizers) {
                    if (canonical(sync.source) != signal) continue;
                    const auto regKey = canonical(sync.registerName);
                    if (regKey == signal || interfaceSignals.contains(regKey) ||
                        !writtenOnlyInDomain(regKey, domain)) {
                        return std::vector<parser::CdcSynchronizerInfo>{};
                    }
                    hasShiftSync = true;
                    synchronizers.push_back({displayNames[signal],
                        sync.registerName + "[0]", sync.registerName + "[1]",
                        process.clock, process.risingEdge, sync.location});
                }
            }
            const auto firstStages = transferDestinations(signal, domain);
            if (firstStages.empty()) return hasShiftSync ? synchronizers : std::vector<parser::CdcSynchronizerInfo>{};
            for (const auto& firstStage : firstStages) {
                if (firstStage == signal || interfaceSignals.contains(firstStage) ||
                    !scalarSignals.contains(firstStage) ||
                    indexedInDomain(firstStage, domain) ||
                    !writtenOnlyInDomain(firstStage, domain) ||
                    hasComplexReadInDomain(firstStage, domain)) {
                    return std::vector<parser::CdcSynchronizerInfo>{};
                }
                const auto secondStages = transferDestinations(firstStage, domain);
                const auto secondStage = std::ranges::find_if(
                    secondStages, [&](const std::string& candidate) {
                        return candidate != signal && candidate != firstStage &&
                               !indexedInDomain(candidate, domain) &&
                               writtenOnlyInDomain(candidate, domain);
                    });
                if (secondStage == secondStages.end()) {
                    return std::vector<parser::CdcSynchronizerInfo>{};
                }
                const auto firstWriter = writers.find(firstStage);
                if (firstWriter == writers.end() || firstWriter->second.empty()) {
                    return std::vector<parser::CdcSynchronizerInfo>{};
                }
                const auto* process = firstWriter->second.front();
                synchronizers.push_back({displayNames[signal], displayNames[firstStage],
                    displayNames[*secondStage], process->clock, process->risingEdge,
                    process->location});
            }
            return synchronizers;
        };
        std::set<std::pair<std::string, std::string>> reported;
        std::set<std::pair<std::string, std::string>> recordedSynchronizers;
        for (const auto& reader : unit.sequentialProcesses) {
            const auto destination = domainKey(reader);
            for (const auto& signal : reader.reads) {
                const auto key = canonical(signal);
                if (timingSignals.contains(key)) continue;
                if (std::ranges::any_of(reader.indexedSignals,
                        [&](const std::string& indexed) { return canonical(indexed) == key; })) continue;
                const auto found = writers.find(key);
                if (found == writers.end()) continue;
                std::set<std::string> sourceDomains;
                std::vector<std::pair<std::string, bool>> activeSourceClocks;
                std::set<std::pair<std::string, bool>> seenSourceClocks;
                for (const auto* writer : found->second) {
                    if (std::ranges::any_of(writer->indexedSignals,
                            [&](const std::string& indexed) { return canonical(indexed) == key; })) {
                        sourceDomains.clear();
                        activeSourceClocks.clear();
                        break;
                    }
                    if (domainKey(*writer) != destination) {
                        if (constraints && !constraints->empty()) {
                            if (constraints->areClocksSynchronous(writer->clock, reader.clock)) {
                                const auto [sLbl, dLbl] = formatClockPairLabels(
                                    writer->clock, writer->risingEdge, reader.clock, reader.risingEdge);
                                addOrMergeCdcCrossing(result, {unit.name, sLbl, dLbl, displayNames[key],
                                    "synchronous-constraint", reader.location});
                                continue;
                            }
                            if (constraints->isExplicitFalsePath(writer->clock, reader.clock)) {
                                const auto [sLbl, dLbl] = formatClockPairLabels(
                                    writer->clock, writer->risingEdge, reader.clock, reader.risingEdge);
                                addOrMergeCdcCrossing(result, {unit.name, sLbl, dLbl, displayNames[key],
                                    "false-path", reader.location});
                                continue;
                            }
                        }
                        sourceDomains.insert(writer->clock +
                            (writer->risingEdge ? " rising" : " falling"));
                        if (seenSourceClocks.emplace(writer->clock, writer->risingEdge).second) {
                            activeSourceClocks.emplace_back(writer->clock, writer->risingEdge);
                        }
                    }
                }
                if (sourceDomains.empty()) continue;
                const auto synchronizers = recognizedSynchronizers(key, destination);
                if (!synchronizers.empty()) {
                    if (recordedSynchronizers.emplace(key, destination).second) {
                        unit.cdcSynchronizers.insert(unit.cdcSynchronizers.end(),
                            synchronizers.begin(), synchronizers.end());
                    }
                    const std::string status = isGrayNamedSignal(displayNames[key])
                        ? "gray-synchronized" : "synchronized";
                    for (const auto& [srcClk, srcRise] : activeSourceClocks) {
                        const auto [sLbl, dLbl] = formatClockPairLabels(
                            srcClk, srcRise, reader.clock, reader.risingEdge);
                        addOrMergeCdcCrossing(result, {unit.name, sLbl, dLbl, displayNames[key],
                            status, reader.location});
                    }
                    continue;
                }
                for (const auto& [srcClk, srcRise] : activeSourceClocks) {
                    const auto [sLbl, dLbl] = formatClockPairLabels(
                        srcClk, srcRise, reader.clock, reader.risingEdge);
                    addOrMergeCdcCrossing(result, {unit.name, sLbl, dLbl, displayNames[key],
                        "unsynchronized", reader.location});
                }
                if (!reported.emplace(key, destination).second) continue;
                std::string sources;
                for (const auto& sourceDomain : sourceDomains) {
                    if (!sources.empty()) sources += ", ";
                    sources += sourceDomain;
                }
                const auto definition = findRule("CDC-DIRECT-CROSSING");
                addViolation(result, "CDC-DIRECT-CROSSING", definition->severity,
                    "Signal " + displayNames[key] + " crosses directly from " + sources +
                        " to " + reader.clock + (reader.risingEdge ? " rising" : " falling"),
                    std::string(definition->description), std::string(definition->recommendation),
                    reader.location.file, reader.location.line, reader.location.column,
                    unit.name, displayNames[key]);
            }
        }
    }
}

void analyzeResetDomainCrossings(AnalysisResult& result) {
    for (const auto& unit : result.structure) {
        const auto canonical = [&](const std::string& name) {
            return unit.kind == parser::DesignUnitKind::VhdlEntity ? lower(name) : name;
        };
        struct ResetUsage {
            std::string displayName;
            core::SourceLocation location;
            std::map<std::string, std::string> domains;
        };
        std::map<std::string, ResetUsage> usages;
        for (const auto& process : unit.sequentialProcesses) {
            const auto domainKey = canonical(process.clock) +
                                   (process.risingEdge ? ":rising" : ":falling");
            const auto domainName = process.clock +
                                    (process.risingEdge ? " rising" : " falling");
            for (const auto& reset : process.resets) {
                if (!reset.asynchronous) continue;
                const auto key = canonical(reset.signal);
                auto [usage, inserted] = usages.try_emplace(
                    key, ResetUsage{reset.signal, reset.location, {}});
                static_cast<void>(inserted);
                usage->second.domains.try_emplace(domainKey, domainName);
            }
        }
        for (const auto& [key, usage] : usages) {
            static_cast<void>(key);
            if (usage.domains.size() < 2) continue;
            std::string domains;
            for (const auto& [domainKey, domainName] : usage.domains) {
                static_cast<void>(domainKey);
                if (!domains.empty()) domains += ", ";
                domains += domainName;
            }
            const auto definition = findRule("RDC-MULTI-CLOCK-ASYNC-RESET");
            addViolation(result, "RDC-MULTI-CLOCK-ASYNC-RESET", definition->severity,
                "Asynchronous reset " + usage.displayName +
                    " directly controls multiple clock domains: " + domains,
                std::string(definition->description), std::string(definition->recommendation),
                usage.location.file, usage.location.line, usage.location.column,
                unit.name, usage.displayName);
        }
    }
}

void analyzeStructure(AnalysisResult& result, const AnalysisOptions& options) {
    std::unordered_map<std::string, std::vector<std::size_t>> definitions;
    for (std::size_t i = 0; i < result.structure.size(); ++i) {
        result.structure[i].topLevel = true;
        definitions[unitKey(result.structure[i])].push_back(i);
    }
    for (const auto& [key, indices] : definitions) {
        static_cast<void>(key);
        if (indices.size() < 2) continue;
        for (const auto index : indices) {
            const auto& unit = result.structure[index];
            addViolation(result, "STRUCT-DUPLICATE-UNIT", Severity::Error,
                         "Duplicate design unit: " + unit.name,
                         "More than one source defines the same module or entity name.",
                         "Rename or remove the duplicate definition so elaboration is deterministic.",
                         unit.location.file, unit.location.line, unit.location.column, unit.name);
        }
    }
    for (const auto& unit : result.structure) {
        for (const auto& duplicate : unit.duplicatePortDeclarations) {
            const auto definition = findRule("STRUCT-DUPLICATE-PORT-DECLARATION");
            addViolation(result, "STRUCT-DUPLICATE-PORT-DECLARATION",
                definition->severity,
                "Design unit " + unit.name + " declares port more than once: " +
                    duplicate.name,
                std::string(definition->description),
                std::string(definition->recommendation),
                duplicate.location.file, duplicate.location.line, duplicate.location.column,
                unit.name, duplicate.name);
        }
        for (const auto& duplicate : unit.duplicateParameterDeclarations) {
            const auto definition = findRule("STRUCT-DUPLICATE-PARAMETER-DECLARATION");
            addViolation(result, "STRUCT-DUPLICATE-PARAMETER-DECLARATION",
                definition->severity,
                "Design unit " + unit.name + " declares parameter or generic more than once: " +
                    duplicate.name,
                std::string(definition->description),
                std::string(definition->recommendation),
                duplicate.location.file, duplicate.location.line, duplicate.location.column,
                unit.name, duplicate.name);
        }
    }

    struct Edge { std::size_t target; const parser::InstanceInfo* instance; };
    std::vector<std::vector<Edge>> graph(result.structure.size());
    for (std::size_t parentIndex = 0; parentIndex < result.structure.size(); ++parentIndex) {
        auto& parent = result.structure[parentIndex];
        for (auto& instance : parent.instances) {
            const auto formalKey = [&](const std::string& name) {
                return parent.kind == parser::DesignUnitKind::VhdlEntity ? lower(name) : name;
            };
            std::set<std::string> connectedFormals;
            std::set<std::string> overriddenParameters;
            for (const auto& override : instance.namedParameterOverrides) {
                if (overriddenParameters.insert(formalKey(override.formal)).second) continue;
                const auto definition = findRule("STRUCT-DUPLICATE-NAMED-PARAMETER");
                addViolation(result, "STRUCT-DUPLICATE-NAMED-PARAMETER",
                    definition->severity,
                    "Instance " + instance.name +
                        " overrides named parameter more than once: " + override.formal,
                    std::string(definition->description),
                    std::string(definition->recommendation),
                    override.location.file, override.location.line, override.location.column,
                    parent.name, override.formal);
            }
            for (const auto& connection : instance.namedConnections) {
                if (connectedFormals.insert(formalKey(connection.formal)).second) continue;
                const auto definition = findRule("STRUCT-DUPLICATE-NAMED-PORT");
                addViolation(result, "STRUCT-DUPLICATE-NAMED-PORT", definition->severity,
                    "Instance " + instance.name + " connects named port more than once: " +
                        connection.formal,
                    std::string(definition->description),
                    std::string(definition->recommendation),
                    connection.location.file, connection.location.line,
                    connection.location.column, parent.name, connection.formal);
            }
            if (parent.kind == parser::DesignUnitKind::VerilogModule &&
                instance.hasNamedConnections && instance.hasPositionalConnections) {
                const auto definition = findRule("STRUCT-MIXED-PORT-CONNECTION-STYLE");
                addViolation(result, "STRUCT-MIXED-PORT-CONNECTION-STYLE",
                    definition->severity,
                    "Instance mixes positional and named port connections: " + instance.name,
                    std::string(definition->description),
                    std::string(definition->recommendation),
                    instance.location.file, instance.location.line,
                    instance.location.column, parent.name);
            }
            if (parent.kind == parser::DesignUnitKind::VerilogModule &&
                instance.hasNamedParameterOverrides &&
                instance.hasPositionalParameterOverrides) {
                const auto definition = findRule("STRUCT-MIXED-PARAMETER-OVERRIDE-STYLE");
                addViolation(result, "STRUCT-MIXED-PARAMETER-OVERRIDE-STYLE",
                    definition->severity,
                    "Instance mixes positional and named parameter overrides: " + instance.name,
                    std::string(definition->description),
                    std::string(definition->recommendation),
                    instance.location.file, instance.location.line,
                    instance.location.column, parent.name);
            }
            if (parent.kind == parser::DesignUnitKind::VhdlEntity &&
                instance.invalidParameterAssociationOrder) {
                const auto definition = findRule("STRUCT-VHDL-ASSOCIATION-ORDER");
                addViolation(result, "STRUCT-VHDL-ASSOCIATION-ORDER",
                    definition->severity,
                    "VHDL generic map has a positional association after a named association: " +
                        instance.name,
                    std::string(definition->description),
                    std::string(definition->recommendation),
                    instance.location.file, instance.location.line,
                    instance.location.column, parent.name);
            }
            if (parent.kind == parser::DesignUnitKind::VhdlEntity &&
                instance.invalidPortAssociationOrder) {
                const auto definition = findRule("STRUCT-VHDL-ASSOCIATION-ORDER");
                addViolation(result, "STRUCT-VHDL-ASSOCIATION-ORDER",
                    definition->severity,
                    "VHDL port map has a positional association after a named association: " +
                        instance.name,
                    std::string(definition->description),
                    std::string(definition->recommendation),
                    instance.location.file, instance.location.line,
                    instance.location.column, parent.name);
            }
            std::optional<std::size_t> resolvedIndex;
            for (const auto& key : targetKeys(parent, instance)) {
                const auto found = definitions.find(key);
                if (found != definitions.end() && found->second.size() == 1) {
                    resolvedIndex = found->second.front();
                    break;
                }
            }
            if (!resolvedIndex) {
                if (declaredBlackBox(parent, instance, options)) {
                    instance.resolved = true;
                    instance.external = true;
                    continue;
                }
                addViolation(result, "STRUCT-UNRESOLVED-INSTANCE", Severity::Info,
                             "Unresolved instance target: " + instance.target,
                             "The instantiated design unit was not found in the analyzed inputs.",
                             "Add the defining HDL file or configure the target as a library/black box.",
                             instance.location.file, instance.location.line,
                             instance.location.column, parent.name);
                continue;
            }
            instance.resolved = true;
            auto& target = result.structure[*resolvedIndex];
            target.topLevel = false;
            std::set<std::string> checkedParameters;
            for (const auto& override : instance.namedParameterOverrides) {
                const auto key = target.kind == parser::DesignUnitKind::VhdlEntity ?
                    lower(override.formal) : override.formal;
                if (!checkedParameters.insert(key).second) continue;
                const bool exists = std::ranges::any_of(target.parameters,
                    [&](const parser::ParameterInfo& parameter) {
                        return target.kind == parser::DesignUnitKind::VhdlEntity ?
                            lower(parameter.name) == key : parameter.name == key;
                    });
                if (exists) continue;
                const auto definition = findRule("STRUCT-UNKNOWN-NAMED-PARAMETER");
                addViolation(result, "STRUCT-UNKNOWN-NAMED-PARAMETER",
                    definition->severity,
                    "Instance " + instance.name + " overrides unknown parameter " +
                        override.formal + " on " + target.name,
                    std::string(definition->description),
                    std::string(definition->recommendation),
                    override.location.file, override.location.line, override.location.column,
                    parent.name, override.formal);
            }
            const auto parameterKey = [&](const std::string& name) {
                return target.kind == parser::DesignUnitKind::VhdlEntity ? lower(name) : name;
            };
            const auto positionalParameterCount = instance.hasPositionalParameterOverrides ?
                instance.parameterOverrideCount - instance.namedParameterOverrides.size() : 0;
            if (parent.kind == parser::DesignUnitKind::VhdlEntity &&
                positionalParameterCount > 0) {
                std::set<std::string> checkedOverlap;
                for (const auto& override : instance.namedParameterOverrides) {
                    const auto key = parameterKey(override.formal);
                    if (!checkedOverlap.insert(key).second) continue;
                    const auto found = std::ranges::find_if(target.parameters,
                        [&](const parser::ParameterInfo& parameter) {
                            return parameterKey(parameter.name) == key;
                        });
                    if (found == target.parameters.end() ||
                        static_cast<std::size_t>(found - target.parameters.begin()) >=
                            positionalParameterCount) continue;
                    const auto definition = findRule("STRUCT-DUPLICATE-NAMED-PARAMETER");
                    addViolation(result, "STRUCT-DUPLICATE-NAMED-PARAMETER",
                        definition->severity,
                        "Instance " + instance.name + " associates parameter both positionally "
                            "and by name: " + override.formal,
                        std::string(definition->description),
                        std::string(definition->recommendation),
                        override.location.file, override.location.line,
                        override.location.column, parent.name, override.formal);
                }
            }
            if (positionalParameterCount > target.parameters.size()) {
                const auto definition = findRule("STRUCT-POSITIONAL-PARAMETER-COUNT");
                addViolation(result, "STRUCT-POSITIONAL-PARAMETER-COUNT",
                    definition->severity,
                    "Instance " + instance.name + " has " +
                        std::to_string(positionalParameterCount) +
                        " positional parameter override(s), but " + target.name + " declares " +
                        std::to_string(target.parameters.size()) + " parameter(s)",
                    std::string(definition->description),
                    std::string(definition->recommendation),
                    instance.location.file, instance.location.line,
                    instance.location.column, parent.name);
            }
            for (std::size_t parameterIndex = 0;
                 parameterIndex < target.parameters.size(); ++parameterIndex) {
                const auto& parameter = target.parameters[parameterIndex];
                if (parameter.hasDefault || parameterIndex < positionalParameterCount) continue;
                const auto key = parameterKey(parameter.name);
                const bool named = std::ranges::any_of(instance.namedParameterOverrides,
                    [&](const parser::NamedParameterOverrideInfo& override) {
                        return parameterKey(override.formal) == key;
                    });
                if (named) continue;
                const auto definition = findRule("STRUCT-MISSING-REQUIRED-PARAMETER");
                addViolation(result, "STRUCT-MISSING-REQUIRED-PARAMETER",
                    definition->severity,
                    "Instance " + instance.name + " does not override required parameter " +
                        parameter.name + " on " + target.name,
                    std::string(definition->description),
                    std::string(definition->recommendation),
                    instance.location.file, instance.location.line,
                    instance.location.column, parent.name, parameter.name);
            }
            std::set<std::string> checkedFormals;
            for (const auto& connection : instance.namedConnections) {
                const auto key = target.kind == parser::DesignUnitKind::VhdlEntity ?
                    lower(connection.formal) : connection.formal;
                if (!checkedFormals.insert(key).second) continue;
                const bool exists = std::ranges::any_of(target.ports,
                    [&](const parser::PortInfo& port) {
                        return target.kind == parser::DesignUnitKind::VhdlEntity ?
                            lower(port.name) == key : port.name == key;
                    });
                if (exists || target.ports.empty()) continue;
                const auto definition = findRule("STRUCT-UNKNOWN-NAMED-PORT");
                addViolation(result, "STRUCT-UNKNOWN-NAMED-PORT", definition->severity,
                    "Instance " + instance.name + " connects unknown port " +
                        connection.formal + " on " + target.name,
                    std::string(definition->description),
                    std::string(definition->recommendation),
                    connection.location.file, connection.location.line,
                    connection.location.column, parent.name, connection.formal);
            }
            if (parent.kind == parser::DesignUnitKind::VhdlEntity &&
                !instance.positionalConnections.empty()) {
                std::set<std::string> checkedOverlap;
                for (const auto& connection : instance.namedConnections) {
                    const auto key = target.kind == parser::DesignUnitKind::VhdlEntity ?
                        lower(connection.formal) : connection.formal;
                    if (!checkedOverlap.insert(key).second) continue;
                    const auto found = std::ranges::find_if(target.ports,
                        [&](const parser::PortInfo& port) {
                            return target.kind == parser::DesignUnitKind::VhdlEntity ?
                                lower(port.name) == key : port.name == key;
                        });
                    if (found == target.ports.end() ||
                        static_cast<std::size_t>(found - target.ports.begin()) >=
                            instance.positionalConnections.size()) continue;
                    const auto definition = findRule("STRUCT-DUPLICATE-NAMED-PORT");
                    addViolation(result, "STRUCT-DUPLICATE-NAMED-PORT",
                        definition->severity,
                        "Instance " + instance.name + " associates port both positionally "
                            "and by name: " + connection.formal,
                        std::string(definition->description),
                        std::string(definition->recommendation),
                        connection.location.file, connection.location.line,
                        connection.location.column, parent.name, connection.formal);
                }
            }
            if (instance.hasPortConnectionList && !instance.hasWildcardConnection &&
                !target.ports.empty()) {
                const auto portKey = [&](const std::string& name) {
                    return target.kind == parser::DesignUnitKind::VhdlEntity ? lower(name) : name;
                };
                for (std::size_t portIndex = 0; portIndex < target.ports.size(); ++portIndex) {
                    const auto& port = target.ports[portIndex];
                    const auto key = portKey(port.name);
                    bool connected = false;
                    const core::SourceLocation* disconnected = nullptr;
                    if (portIndex < instance.positionalConnections.size()) {
                        const auto& positional = instance.positionalConnections[portIndex];
                        connected = positional.actualConnected;
                        if (!connected) disconnected = &positional.location;
                    }
                    for (const auto& connection : instance.namedConnections) {
                        if (portKey(connection.formal) != key) continue;
                        if (connection.actualConnected) connected = true;
                        else if (!disconnected) disconnected = &connection.location;
                    }
                    if (connected) continue;
                    const auto& issueLocation = disconnected ? *disconnected : instance.location;
                    if (port.direction == parser::PortDirection::Input && !port.hasDefault) {
                        const auto definition = findRule("STRUCT-UNCONNECTED-INPUT-PORT");
                        addViolation(result, "STRUCT-UNCONNECTED-INPUT-PORT", definition->severity,
                            "Instance " + instance.name + " leaves required input unconnected: " +
                                port.name,
                            std::string(definition->description),
                            std::string(definition->recommendation),
                            issueLocation.file, issueLocation.line, issueLocation.column,
                            parent.name, port.name);
                    } else if (port.direction == parser::PortDirection::Output ||
                               port.direction == parser::PortDirection::Inout) {
                        const auto definition = findRule("STRUCT-UNCONNECTED-OUTPUT-PORT");
                        addViolation(result, "STRUCT-UNCONNECTED-OUTPUT-PORT", definition->severity,
                            "Instance " + instance.name + " leaves output or inout unconnected: " +
                                port.name,
                            std::string(definition->description),
                            std::string(definition->recommendation),
                            issueLocation.file, issueLocation.line, issueLocation.column,
                            parent.name, port.name);
                    }
                }
            }
            if (instance.hasPortConnectionList && !target.ports.empty() &&
                instance.positionalConnections.size() > target.ports.size()) {
                const auto definition = findRule("STRUCT-POSITIONAL-PORT-COUNT");
                addViolation(result, "STRUCT-POSITIONAL-PORT-COUNT", definition->severity,
                    "Instance " + instance.name + " has " +
                        std::to_string(instance.positionalConnections.size()) +
                        " positional connection(s), but " + target.name + " declares " +
                        std::to_string(target.ports.size()) + " port(s)",
                    std::string(definition->description),
                    std::string(definition->recommendation),
                    instance.location.file, instance.location.line,
                    instance.location.column, parent.name);
            }
            graph[parentIndex].push_back({*resolvedIndex, &instance});
        }
    }

    std::vector<int> color(result.structure.size(), 0);
    std::function<void(std::size_t)> visit = [&](std::size_t node) {
        color[node] = 1;
        for (const auto& edge : graph[node]) {
            if (color[edge.target] == 0) {
                visit(edge.target);
            } else if (color[edge.target] == 1) {
                const auto& parent = result.structure[node];
                addViolation(result, "STRUCT-RECURSIVE-INSTANCE", Severity::Error,
                             "Recursive instance hierarchy: " + edge.instance->target,
                             "The instance creates a cycle in the design-unit hierarchy.",
                             "Break the recursive module/entity instantiation chain.",
                             edge.instance->location.file, edge.instance->location.line,
                             edge.instance->location.column, parent.name);
            }
        }
        color[node] = 2;
    };
    for (std::size_t i = 0; i < result.structure.size(); ++i) {
        if (color[i] == 0) visit(i);
    }
}

void analyzeHierarchicalClockDomainCrossings(AnalysisResult& result,
                                             const project::ConstraintModel* constraints = nullptr) {
    std::unordered_map<std::string, const parser::DesignUnitInfo*> uniqueUnits;
    std::unordered_map<std::string, std::size_t> unitCounts;
    for (const auto& unit : result.structure) {
        ++unitCounts[unitKey(unit)];
        uniqueUnits[unitKey(unit)] = &unit;
    }
    for (const auto& [key, count] : unitCounts) {
        if (count != 1) uniqueUnits.erase(key);
    }

    struct DomainEndpoint {
        std::string domainKey;
        std::string domainLabel;
        std::string clockName;
        bool risingEdge{true};
        std::string endpointLabel;
        core::SourceLocation location;
        bool hierarchical{false};
        bool synchronized{false};
    };

    for (const auto& parent : result.structure) {
        if (parent.instances.empty()) continue;
        const auto pCanon = [&](const std::string& name) {
            return parent.kind == parser::DesignUnitKind::VhdlEntity ? lower(name) : name;
        };
        std::unordered_set<std::string> parentTimingSignals;
        for (const auto& clk : parent.clocks) parentTimingSignals.insert(pCanon(clk.signal));
        for (const auto& rst : parent.resets) parentTimingSignals.insert(pCanon(rst.signal));

        std::unordered_map<std::string, std::vector<DomainEndpoint>> writers;
        std::unordered_map<std::string, std::vector<DomainEndpoint>> readers;
        std::unordered_map<std::string, std::string> displayNames;

        // 1. Collect parent-local sequential endpoints.
        std::set<std::pair<std::string, std::string>> parentSynchronized;
        for (const auto& sync : parent.cdcSynchronizers) {
            parentSynchronized.emplace(
                pCanon(sync.sourceSignal),
                pCanon(sync.destinationClock) + (sync.risingEdge ? ":rising" : ":falling"));
        }
        for (const auto& proc : parent.sequentialProcesses) {
            const auto domKey = pCanon(proc.clock) + (proc.risingEdge ? ":rising" : ":falling");
            const auto domLabel = proc.clock + (proc.risingEdge ? " rising" : " falling");
            for (const auto& w : proc.writes) {
                const auto k = pCanon(w);
                if (parentTimingSignals.contains(k)) continue;
                if (std::ranges::any_of(proc.indexedSignals, [&](const std::string& idx) { return pCanon(idx) == k; })) continue;
                writers[k].push_back({domKey, domLabel, proc.clock, proc.risingEdge,
                    parent.name, proc.location, false, false});
                displayNames.try_emplace(k, w);
            }
            for (const auto& r : proc.reads) {
                const auto k = pCanon(r);
                if (parentTimingSignals.contains(k)) continue;
                if (std::ranges::any_of(proc.indexedSignals, [&](const std::string& idx) { return pCanon(idx) == k; })) continue;
                readers[k].push_back({domKey, domLabel, proc.clock, proc.risingEdge,
                    parent.name, proc.location, false, parentSynchronized.contains({k, domKey})});
                displayNames.try_emplace(k, r);
            }
        }

        // 2. Collect resolved child-instance port endpoints mapped into parent clock domains.
        for (const auto& inst : parent.instances) {
            if (!inst.resolved || inst.external) continue;
            const parser::DesignUnitInfo* child = nullptr;
            for (const auto& key : targetKeys(parent, inst)) {
                const auto found = uniqueUnits.find(key);
                if (found != uniqueUnits.end()) { child = found->second; break; }
            }
            if (!child || child->sequentialProcesses.empty()) continue;

            const auto cCanon = [&](const std::string& name) {
                return child->kind == parser::DesignUnitKind::VhdlEntity ? lower(name) : name;
            };
            std::unordered_map<std::string, parser::PortDirection> childPortDirs;
            for (const auto& port : child->ports) {
                childPortDirs[cCanon(port.name)] = port.direction;
            }
            // Map child formal port -> parent actual signal identifier.
            std::unordered_map<std::string, std::string> formalToActual;
            for (const auto& conn : inst.namedConnections) {
                if (conn.actualConnected && !conn.actualIdentifier.empty()) {
                    formalToActual[cCanon(conn.formal)] = conn.actualIdentifier;
                }
            }
            for (std::size_t pi = 0; pi < inst.positionalConnections.size() && pi < child->ports.size(); ++pi) {
                const auto& conn = inst.positionalConnections[pi];
                if (conn.actualConnected && !conn.actualIdentifier.empty()) {
                    formalToActual.try_emplace(cCanon(child->ports[pi].name), conn.actualIdentifier);
                }
            }
            // Track signals synchronized inside the child unit (both classic 2-FF and shift-register).
            std::set<std::pair<std::string, std::string>> childSynced;
            for (const auto& sync : child->cdcSynchronizers) {
                childSynced.emplace(
                    cCanon(sync.sourceSignal),
                    cCanon(sync.destinationClock) + (sync.risingEdge ? ":rising" : ":falling"));
            }
            for (const auto& cproc : child->sequentialProcesses) {
                const auto cDom = cCanon(cproc.clock) + (cproc.risingEdge ? ":rising" : ":falling");
                for (const auto& s : cproc.shiftSynchronizers) {
                    const auto sk = cCanon(s.source);
                    if (std::ranges::none_of(cproc.complexReads, [&](const std::string& cr) { return cCanon(cr) == sk; })) {
                        childSynced.emplace(sk, cDom);
                    }
                }
                // Classic 2-FF sync on child input port inside a single-clock child unit.
                for (const auto& t1 : cproc.directTransfers) {
                    const auto srcKey = cCanon(t1.source);
                    const auto stage1 = cCanon(t1.destination);
                    if (std::ranges::any_of(cproc.complexReads, [&](const std::string& cr) { return cCanon(cr) == srcKey; })) continue;
                    const bool hasStage2 = std::ranges::any_of(cproc.directTransfers, [&](const auto& t2) {
                        return cCanon(t2.source) == stage1 && cCanon(t2.destination) != stage1 &&
                               cCanon(t2.destination) != srcKey;
                    });
                    if (hasStage2) childSynced.emplace(srcKey, cDom);
                }
            }

            std::unordered_set<std::string> childTimingSignals;
            for (const auto& clk : child->clocks) childTimingSignals.insert(cCanon(clk.signal));
            for (const auto& rst : child->resets) childTimingSignals.insert(cCanon(rst.signal));

            for (const auto& cproc : child->sequentialProcesses) {
                const auto clkActualIt = formalToActual.find(cCanon(cproc.clock));
                if (clkActualIt == formalToActual.end()) continue;
                const auto& parentClk = clkActualIt->second;
                const auto parentDomKey = pCanon(parentClk) + (cproc.risingEdge ? ":rising" : ":falling");
                const auto parentDomLabel = parentClk + (cproc.risingEdge ? " rising" : " falling");
                const auto cDom = cCanon(cproc.clock) + (cproc.risingEdge ? ":rising" : ":falling");
                parentTimingSignals.insert(pCanon(parentClk));

                for (const auto& w : cproc.writes) {
                    const auto ck = cCanon(w);
                    if (childTimingSignals.contains(ck)) continue;
                    const auto dirIt = childPortDirs.find(ck);
                    if (dirIt == childPortDirs.end() ||
                        (dirIt->second != parser::PortDirection::Output &&
                         dirIt->second != parser::PortDirection::Inout)) continue;
                    const auto actIt = formalToActual.find(ck);
                    if (actIt == formalToActual.end()) continue;
                    const auto pk = pCanon(actIt->second);
                    writers[pk].push_back({parentDomKey, parentDomLabel, parentClk, cproc.risingEdge,
                        inst.name + "." + w, inst.location, true, false});
                    displayNames.try_emplace(pk, actIt->second);
                }
                for (const auto& r : cproc.reads) {
                    const auto ck = cCanon(r);
                    if (childTimingSignals.contains(ck)) continue;
                    const auto dirIt = childPortDirs.find(ck);
                    if (dirIt == childPortDirs.end() ||
                        (dirIt->second != parser::PortDirection::Input &&
                         dirIt->second != parser::PortDirection::Inout)) continue;
                    const auto actIt = formalToActual.find(ck);
                    if (actIt == formalToActual.end()) continue;
                    const auto pk = pCanon(actIt->second);
                    readers[pk].push_back({parentDomKey, parentDomLabel, parentClk, cproc.risingEdge,
                        inst.name + "." + r, inst.location, true, childSynced.contains({ck, cDom})});
                    displayNames.try_emplace(pk, actIt->second);
                }
            }
        }

        // 3. Emit cross-module CDC violations and populate CDC matrix where at least one endpoint crosses an instance boundary.
        std::set<std::tuple<std::string, std::string, std::string>> reported;
        for (const auto& [sigKey, dstList] : readers) {
            if (parentTimingSignals.contains(sigKey)) continue;
            const auto srcIt = writers.find(sigKey);
            if (srcIt == writers.end()) continue;
            for (const auto& dst : dstList) {
                for (const auto& src : srcIt->second) {
                    if (!src.hierarchical && !dst.hierarchical) continue;
                    if (src.domainKey == dst.domainKey) continue;
                    const auto [srcLbl, dstLbl] = formatClockPairLabels(
                        src.clockName, src.risingEdge, dst.clockName, dst.risingEdge);
                    if (constraints && !constraints->empty()) {
                        if (constraints->areClocksSynchronous(src.clockName, dst.clockName)) {
                            addOrMergeCdcCrossing(result, {parent.name, srcLbl, dstLbl,
                                displayNames[sigKey], "synchronous-constraint", dst.location});
                            continue;
                        }
                        if (constraints->isExplicitFalsePath(src.clockName, dst.clockName)) {
                            addOrMergeCdcCrossing(result, {parent.name, srcLbl, dstLbl,
                                displayNames[sigKey], "false-path", dst.location});
                            continue;
                        }
                    }
                    if (dst.synchronized) {
                        const std::string status = isGrayNamedSignal(displayNames[sigKey])
                            ? "gray-synchronized" : "synchronized";
                        addOrMergeCdcCrossing(result, {parent.name, srcLbl, dstLbl,
                            displayNames[sigKey], status, dst.location});
                        continue;
                    }
                    addOrMergeCdcCrossing(result, {parent.name, srcLbl, dstLbl,
                        displayNames[sigKey], "unsynchronized", dst.location});
                    if (!reported.emplace(sigKey, src.domainKey, dst.domainKey).second) continue;
                    const auto definition = findRule("CDC-DIRECT-CROSSING");
                    addViolation(result, "CDC-DIRECT-CROSSING", definition->severity,
                        "Signal " + displayNames[sigKey] + " crosses clock domains across hierarchy from " +
                            src.endpointLabel + " (" + src.domainLabel + ") to " +
                            dst.endpointLabel + " (" + dst.domainLabel + ")",
                        std::string(definition->description), std::string(definition->recommendation),
                        dst.location.file, dst.location.line, dst.location.column,
                        parent.name, displayNames[sigKey]);
                }
            }
        }
    }
}

// Expand Verilog once in the caller's source order, for generic and standard analysis.
// Every later consumer receives the same immutable per-root result.
std::vector<std::optional<parser::FrontendPreprocessorResult>> prepareFrontendInputs(
    std::span<const core::SourceFile> sources,const AnalysisOptions& options) {
    std::vector<std::optional<parser::FrontendPreprocessorResult>> inputs(sources.size());
    if(options.countOnly) return inputs;
    parser::FrontendPreprocessorSession session;
    for(std::size_t i=0;i<sources.size();++i) {
        if(sources[i].language()!=core::HdlLanguage::Verilog &&
           sources[i].language()!=core::HdlLanguage::SystemVerilog) continue;
        inputs[i]=session.expand(sources[i],{options.includeDirectories,options.defines});
    }
    return inputs;
}

void filterCommentedCodeViolations(AnalysisResult& result,
                                   std::span<const core::SourceFile> sources) {
    if (result.violations.empty() || sources.empty()) return;
    std::unordered_map<std::string, std::vector<SourceLineKind>> masks;
    masks.reserve(sources.size() * 2 + 1);
    for (const auto& source : sources) {
        masks.emplace(core::pathToGenericUtf8(source.path().lexically_normal()), classifySourceLines(source));
    }
    std::unordered_map<std::filesystem::path::string_type, const std::vector<SourceLineKind>*> nativeMaskCache;
    nativeMaskCache.reserve(sources.size() * 2 + 16);
    std::erase_if(result.violations, [&](const Violation& v) {
        if (v.line == 0 || v.file.empty()) return false;
        // File-level / comment-syntax / comment-ratio / genuine synthesis-pragma rules stay intact.
        if (v.ruleId == "SYNTAX-UNTERMINATED-COMMENT" ||
            v.ruleId == "GJB10157.5.1.1" ||
            v.ruleId == "GJB10157.5.1.8" ||
            v.ruleId == "GJB9765.4.13.a" ||
            v.ruleId == "GJB10157.12.1") {
            return false;
        }
        const std::vector<SourceLineKind>* mask = nullptr;
        const auto& nativeFile = v.file.native();
        if (const auto nit = nativeMaskCache.find(nativeFile); nit != nativeMaskCache.end()) {
            mask = nit->second;
        } else {
            const auto it = masks.find(core::pathToGenericUtf8(v.file.lexically_normal()));
            mask = (it == masks.end()) ? nullptr : &it->second;
            nativeMaskCache.emplace(nativeFile, mask);
        }
        if (!mask) return false;
        const std::size_t idx = v.line - 1;
        return idx < mask->size() && (*mask)[idx] == SourceLineKind::CommentedCodeOnly;
    });
}

void applyPostStandardFilters(AnalysisResult& result, const AnalysisOptions& options) {
    if (!options.severityOverrides.empty()) {
        std::unordered_map<std::string, Severity> overrides;
        for (const auto& ov : options.severityOverrides) overrides[ov.ruleId] = ov.severity;
        for (auto& v : result.violations) {
            if (const auto it = overrides.find(v.ruleId); it != overrides.end()) {
                v.severity = it->second;
            } else {
                const auto pubId = standardRuleDisplayId(v.ruleId);
                if (const auto it2 = overrides.find(pubId); it2 != overrides.end()) {
                    v.severity = it2->second;
                }
            }
        }
        result.severityOverrides = options.severityOverrides;
    }
    if (options.mandatoryOnly) {
        std::unordered_set<std::string_view> compulsoryClauses;
        for (const auto& entry : standardRuleInventory()) {
            if (entry.compulsory) compulsoryClauses.insert(entry.clauseId);
        }
        std::erase_if(result.violations, [&](const Violation& v) {
            if (v.ruleId.starts_with("GJB")) {
                return !compulsoryClauses.contains(v.ruleId);
            }
            return v.severity != Severity::Error && v.severity != Severity::Critical;
        });
    }
    if (!options.waivers.empty()) {
        auto waived = applyStructuredWaivers(result.violations, options.waivers, result.projectRoot);
        result.waivedViolations.insert(result.waivedViolations.end(),
            std::make_move_iterator(waived.begin()),
            std::make_move_iterator(waived.end()));
    }
}

std::filesystem::path computeEffectiveProjectRoot(
    const AnalysisOptions& options,
    const std::vector<std::filesystem::path>& inputPaths,
    const std::vector<core::SourceFile>& sources) {
    if (options.projectRoot && !options.projectRoot->empty()) {
        std::error_code ec;
        const auto abs = std::filesystem::absolute(*options.projectRoot, ec);
        return (ec ? *options.projectRoot : abs).lexically_normal();
    }
    std::vector<std::filesystem::path> dirs;
    auto pushDir = [&](const std::filesystem::path& p) {
        if (p.empty()) return;
        std::error_code ec;
        std::filesystem::path abs = std::filesystem::absolute(p, ec);
        if (ec) abs = p;
        abs = abs.lexically_normal();
        std::error_code sec;
        if (std::filesystem::is_directory(abs, sec) && !sec) {
            dirs.push_back(abs);
        } else if (abs.has_parent_path()) {
            dirs.push_back(abs.parent_path());
        }
    };
    for (const auto& p : inputPaths) pushDir(p);
    if (dirs.empty()) {
        for (const auto& s : sources) pushDir(s.path());
    }
    if (dirs.empty()) {
        std::error_code ec;
        const auto cwd = std::filesystem::current_path(ec);
        return ec ? std::filesystem::path{} : cwd.lexically_normal();
    }
    // Common ancestor directory across all input/source directories.
    std::filesystem::path common = dirs.front();
    for (std::size_t i = 1; i < dirs.size(); ++i) {
        std::filesystem::path next;
        auto itA = common.begin();
        auto itB = dirs[i].begin();
        while (itA != common.end() && itB != dirs[i].end() && *itA == *itB) {
            next /= *itA;
            ++itA;
            ++itB;
        }
        common = std::move(next);
        if (common.empty()) break;
    }
    return common.lexically_normal();
}

void populateGenericVisualSummaries(std::span<const core::SourceFile> sources,
                                    const project::ConstraintModel* constraints,
                                    AnalysisResult& result) {
    std::vector<std::shared_ptr<const std::vector<parser::HdlToken>>> tokenViews;
    tokenViews.reserve(sources.size());
    for (const auto& s : sources) tokenViews.push_back(parser::tokenizeView(s));
    const auto designIr = ir::buildDesignIr(sources, tokenViews);
    ir::populateVisualDesignSummaries(designIr, constraints, result);
}

} // namespace

void analyzeProjectStructure(AnalysisResult& result,const AnalysisOptions& options) {
    analyzeStructure(result,options);
}

void mergeTimingInfo(AnalysisResult& result, parser::UnitTimingInfo timing) {
    std::vector<parser::DesignUnitInfo*> matches;
    for (auto& candidate : result.structure) {
        if (candidate.kind != timing.kind) continue;
        const bool sameName = candidate.kind == parser::DesignUnitKind::VhdlEntity ?
            equalInsensitive(candidate.name, timing.designUnit) :
            candidate.name == timing.designUnit;
        if (sameName) matches.push_back(&candidate);
    }
    if (matches.size() != 1) return;
    auto& unit = *matches.front();
    const bool vhdl = (unit.kind == parser::DesignUnitKind::VhdlEntity);
    const auto normKey = [&](std::string_view s) {
        return vhdl ? lower(std::string(s)) : std::string(s);
    };

    if (!timing.scalarSignals.empty()) {
        std::unordered_set<std::string> seenScalars;
        seenScalars.reserve(unit.scalarSignals.size() + timing.scalarSignals.size());
        for (const auto& existing : unit.scalarSignals) seenScalars.insert(normKey(existing));
        for (auto& signal : timing.scalarSignals) {
            if (seenScalars.insert(normKey(signal)).second) {
                unit.scalarSignals.push_back(std::move(signal));
            }
        }
    }

    if (!timing.clocks.empty()) {
        std::unordered_set<std::string> seenClocks;
        seenClocks.reserve(unit.clocks.size() + timing.clocks.size());
        const auto clkKey = [&](const parser::ClockInfo& c) {
            auto k = normKey(c.signal);
            k.push_back(c.risingEdge ? '+' : '-');
            return k;
        };
        for (const auto& existing : unit.clocks) seenClocks.insert(clkKey(existing));
        for (auto& clock : timing.clocks) {
            if (seenClocks.insert(clkKey(clock)).second) {
                unit.clocks.push_back(std::move(clock));
            }
        }
    }

    if (!timing.resets.empty()) {
        std::unordered_map<std::string, std::size_t> resetIndex;
        resetIndex.reserve(unit.resets.size() + timing.resets.size());
        for (std::size_t idx = 0; idx < unit.resets.size(); ++idx) {
            resetIndex.emplace(normKey(unit.resets[idx].signal), idx);
        }
        for (auto& reset : timing.resets) {
            const auto key = normKey(reset.signal);
            const auto found = resetIndex.find(key);
            if (found == resetIndex.end()) {
                resetIndex.emplace(key, unit.resets.size());
                unit.resets.push_back(std::move(reset));
                continue;
            }
            auto& existing = unit.resets[found->second];
            const bool polarityConflict =
                (reset.activeHighObserved && existing.activeLowObserved) ||
                (reset.activeLowObserved && existing.activeHighObserved);
            existing.synchronousObserved = existing.synchronousObserved ||
                                           reset.synchronousObserved;
            existing.asynchronousObserved = existing.asynchronousObserved ||
                                            reset.asynchronousObserved;
            existing.activeHighObserved = existing.activeHighObserved ||
                                          reset.activeHighObserved;
            existing.activeLowObserved = existing.activeLowObserved ||
                                         reset.activeLowObserved;
            if (reset.asynchronous) {
                existing.asynchronous = true;
                existing.activeHigh = reset.activeHigh;
            }
            if (reset.asynchronous || polarityConflict) {
                existing.location = std::move(reset.location);
            }
        }
    }

    if (!timing.sequentialProcesses.empty()) {
        // Cache normalized file path string once per distinct raw path string to avoid O(P^2) lexically_normal()!
        std::unordered_map<std::string, std::string> normalizedPathCache;
        const auto normFile = [&](const std::filesystem::path& p) -> const std::string& {
            const auto raw = core::pathToUtf8(p);
            auto [it, inserted] = normalizedPathCache.try_emplace(raw);
            if (inserted) it->second = core::pathToUtf8(p.lexically_normal());
            return it->second;
        };
        const auto procKey = [&](const parser::SequentialProcessInfo& proc) {
            std::string k = normKey(proc.clock);
            k.push_back(proc.risingEdge ? '+' : '-');
            k.push_back('|');
            k += normFile(proc.location.file);
            k.push_back(':');
            k += std::to_string(proc.location.line);
            k.push_back(':');
            k += std::to_string(proc.location.column);
            return k;
        };
        std::unordered_set<std::string> seenProcs;
        seenProcs.reserve(unit.sequentialProcesses.size() + timing.sequentialProcesses.size());
        for (const auto& existing : unit.sequentialProcesses) seenProcs.insert(procKey(existing));
        unit.sequentialProcesses.reserve(unit.sequentialProcesses.size() + timing.sequentialProcesses.size());
        for (auto& process : timing.sequentialProcesses) {
            if (seenProcs.insert(procKey(process)).second) {
                unit.sequentialProcesses.push_back(std::move(process));
            }
        }
    }
}


Analyzer::Analyzer(AnalysisOptions options) : options_(std::move(options)) {}

std::string_view severityName(Severity severity) noexcept {
    switch (severity) {
    case Severity::Critical: return "critical";
    case Severity::Error: return "error";
    case Severity::Warning: return "warning";
    case Severity::Suggestion: return "suggestion";
    case Severity::Info: return "info";
    }
    return "unknown";
}

core::HdlLanguage Analyzer::languageFromPath(const std::filesystem::path& path) noexcept {
    const auto extension = lower(core::pathToUtf8(path.extension()));
    if (extension == ".sv" || extension == ".svh") return core::HdlLanguage::SystemVerilog;
    if (extension == ".v" || extension == ".vh") return core::HdlLanguage::Verilog;
    if (extension == ".vhd" || extension == ".vhdl") return core::HdlLanguage::Vhdl;
    return core::HdlLanguage::Unknown;
}

AnalysisResult Analyzer::analyzeSource(const core::SourceFile& source) const {
    parser::ParseCacheScope parseCache;
    if (options_.isCancelled()) {
        AnalysisResult cancelled;
        cancelled.standardId = options_.standardId;
        cancelled.cancelled = true;
        cancelled.completeness = reduceAnalysisCompleteness(cancelled, options_);
        return cancelled;
    }
    const auto inputs=prepareFrontendInputs(std::span<const core::SourceFile>(&source,1),options_);
    auto res = analyzeSourceImpl(source,true,inputs[0] ? &*inputs[0] : nullptr);
    res.projectRoot = computeEffectiveProjectRoot(options_, {}, {source});
    res.countOnlyScope = options_.countOnly;
    if (!options_.countOnly) res.rulesStageExecuted = true;
    res.completeness = reduceAnalysisCompleteness(res, options_);
    return res;
}

AnalysisResult Analyzer::analyzeSourceImpl(const core::SourceFile& source,
                                           bool runTimingRules,
                                           const parser::FrontendPreprocessorResult* frontend,
                                           std::vector<parser::DesignUnitInfo>* sourceBoundStructure,
                                           std::size_t inputOrdinal,
                                           const parser::VhdlProjectTypeContext* externalVhdlTypeCtx) const {
    AnalysisResult result;
    result.severityOverrides = options_.severityOverrides;
    result.standardId = options_.standardId;
    result.verilogHeaderPolicy = options_.verilogHeaderPolicy;
    result.verilogKeywordPolicy = options_.verilogKeywordPolicy;
    result.powerOnPolicy = options_.powerOnPolicy;
    if (source.language() == core::HdlLanguage::Unknown) {
        result.errors.push_back("Unsupported HDL file extension: " + core::pathToUtf8(source.path()));
        return result;
    }
    result.sourceSnapshots.push_back(source);
    if (frontend) result.sourceSnapshots.insert(result.sourceSnapshots.end(),
        frontend->includedSources.begin(), frontend->includedSources.end());
    result.filesAnalyzed = 1;
    result.lineStatistics.append(countSourceLines(source));
    if (options_.countOnly) return result;
    const auto preprocessed = parser::preprocess(
        source, {options_.includeDirectories, options_.defines},frontend);
    const auto profile=findStandardProfile(options_.standardId);
    const bool needsSourceBound=profile && profile->id=="GJB10157-2021";
    AnalysisResult boundModel;
    if(!frontend || needsSourceBound) {
        boundModel.structure=parser::parseDesignUnits(preprocessed.source);
        for(auto& timing:parser::extractTimingInfo(preprocessed.source)) mergeTimingInfo(boundModel,std::move(timing));
    }
    std::vector<parser::DesignUnitInfo> boundUnits;
    std::optional<parser::FrontendSourceView> sourceView;
    const core::SourceFile* modelInput=&preprocessed.source;
    bool modelAdmitted=preprocessed.issues.empty();
    if(frontend) {
        sourceView.emplace(source,*frontend);
        modelInput=&sourceView->input();
        modelAdmitted=sourceView->admitted();
        if(modelAdmitted) {
            if (needsSourceBound && modelInput->content() == preprocessed.source.content()) {
                result.structure = boundModel.structure;
            } else {
                // Merge while positions are still virtual: separate expanded
                // processes can later report on the same physical invocation line.
                result.structure=parser::parseDesignUnits(*modelInput);
                for(auto& timing:parser::extractTimingInfo(*modelInput)) mergeTimingInfo(result,std::move(timing));
            }
            for(auto& unit:result.structure) unit=sourceView->report(std::move(unit));
        }
        boundUnits=std::move(boundModel.structure);
    } else {
        result.structure=std::move(boundModel.structure);
        if(needsSourceBound) boundUnits=result.structure;
    }
    if(sourceBoundStructure)
        sourceBoundStructure->insert(sourceBoundStructure->end(),
            std::make_move_iterator(boundUnits.begin()),std::make_move_iterator(boundUnits.end()));
    project::ConstraintModel localConstraints;
    const project::ConstraintModel* constraintsPtr = nullptr;
    if (runTimingRules && !options_.constraintFiles.empty()) {
        localConstraints = project::loadConstraintFiles(options_.constraintFiles);
        for (const auto& ce : localConstraints.errors) {
            result.errors.push_back(ce);
            result.recordedReasons.push_back(CompletenessReason{
                "constraint_load_failed", "preprocess", "constraints", ce
            });
        }
        if (!localConstraints.empty()) constraintsPtr = &localConstraints;
    }
    if (runTimingRules) {
        analyzeTimingConsistency(result);
        analyzeUnusedAsynchronousResets(result);
        analyzeMultipleClocksPerProcess(result);
        analyzeDirectClockDomainCrossings(result, constraintsPtr);
        analyzeResetDomainCrossings(result);
    }
    result.designUnits = result.structure.size();
    const auto& preprocessingIssues=frontend && !needsSourceBound && frontend->issues.empty()
        ? frontend->issues : preprocessed.issues;
    for (const auto& issue : preprocessingIssues) {
        addViolation(result, issue.ruleId, Severity::Error, issue.message,
                     "The HDL preprocessor could not resolve the source configuration reliably.",
                     "Correct the directive or configure the required macro/include directory.",
                     issue.location.file, issue.location.line, issue.location.column);
        const bool isMissingInclude =
            issue.message.find("include") != std::string::npos ||
            issue.message.find("Include") != std::string::npos ||
            issue.ruleId.find("INCLUDE") != std::string::npos;
        result.recordedReasons.push_back(CompletenessReason{
            isMissingInclude ? "missing_include" : "preprocess_failed",
            "preprocess",
            core::pathToGenericUtf8(issue.location.file.empty() ? source.path() : issue.location.file),
            issue.message
        });
    }
    if (!modelAdmitted) {
        if (preprocessingIssues.empty()) {
            result.recordedReasons.push_back(CompletenessReason{
                "preprocess_failed", "preprocess", core::pathToGenericUtf8(source.path()),
                "前端预处理未接纳该源文件，已跳过语义与结构模型构建"
            });
        }
        result.recordedReasons.push_back(CompletenessReason{
            "semantic_skipped", "semantic", core::pathToGenericUtf8(source.path()),
            "由于预处理未接纳源文件，语义分析已跳过"
        });
    }
    const bool physicalSyntaxFallback=frontend && !modelAdmitted &&
        std::ranges::none_of(*parser::tokenizeView(source),[](const auto& token){return token.text=="`";});
    const auto syntaxIssues=modelAdmitted ? parser::checkSyntax(*modelInput) :
        physicalSyntaxFallback ? parser::checkSyntax(source) : std::vector<parser::SyntaxIssue>{};
    std::size_t syntaxOccurrence{};
    for (const auto& issue : syntaxIssues) {
        const auto at=sourceView && !physicalSyntaxFallback ? sourceView->report(issue.location) : issue.location;
        addViolation(result, issue.ruleId, Severity::Error, issue.message,
                     "The HDL source is structurally malformed, so later lint results may be incomplete.",
                     "Correct the source syntax at this location and run the analyzer again.",
                     at.file, at.line, at.column);
        if(sourceView && !physicalSyntaxFallback)
            result.violations.back().identity=DiagnosticIdentity{inputOrdinal,issue.ruleId,
                syntaxOccurrence,issue.location,!sourceView->reportLocation(issue.location).exactToken};
        ++syntaxOccurrence;
        result.recordedReasons.push_back(CompletenessReason{
            "syntax_parse_failed", "parse",
            core::pathToGenericUtf8(at.file.empty() ? source.path() : at.file),
            issue.message
        });
    }
    const auto semanticIssues=modelAdmitted
        ? parser::analyzeSemantics(*modelInput, externalVhdlTypeCtx)
        : std::vector<parser::SemanticIssue>{};
    std::size_t semanticOccurrence{};
    for (const auto& issue : semanticIssues) {
        const auto at=sourceView ? sourceView->report(issue.location) : issue.location;
        const auto definition = findRule(issue.ruleId);
        const auto severity = definition ? definition->severity : Severity::Warning;
        addViolation(result, issue.ruleId, severity, issue.message,
                     issue.description, issue.recommendation, at.file,
                     at.line, at.column, issue.designUnit, issue.signal);
        if(sourceView)
            result.violations.back().identity=DiagnosticIdentity{inputOrdinal,issue.ruleId,
                semanticOccurrence,issue.location,!sourceView->reportLocation(issue.location).exactToken};
        ++semanticOccurrence;
    }
    const auto rawLines = splitLines(source.content());
    analyzeCommon(source, rawLines, result);
    applySeverityOverrides(result, options_);
    const std::array<const parser::FrontendPreprocessorResult*,1> inputs{frontend};
    const auto waiverViews=waiverInputViews(std::span<const core::SourceFile>(&source,1),inputs);
    filterViolations(result,waiverViews,options_);
    if (runTimingRules) {
        applyStandardProfile(result,std::span<const core::SourceFile>(&source,1),options_,inputs,std::move(boundUnits));
        if (options_.standardId.empty()) {
            populateGenericVisualSummaries(std::span<const core::SourceFile>(&source, 1), constraintsPtr, result);
        }
        filterCommentedCodeViolations(result, std::span<const core::SourceFile>(&source, 1));
        applyPostStandardFilters(result, options_);
    }
    std::ranges::sort(result.violations, [](const Violation& a, const Violation& b) {
        return std::tie(a.file, a.line, a.column, a.ruleId) <
               std::tie(b.file, b.line, b.column, b.ruleId);
    });
    return result;
}

AnalysisResult Analyzer::analyzePaths(const std::vector<std::filesystem::path>& inputs) const {
    std::vector<std::string> inputErrors;
    std::vector<CompletenessReason> discoveryReasons;
    std::vector<std::filesystem::path> files;
    std::set<std::filesystem::path> seenFiles;
    bool cancelled = options_.isCancelled();
    const auto appendFile=[&](const std::filesystem::path& file) {
        if(seenFiles.insert(file).second) files.push_back(file);
    };

    // M3-B02: Validate explicitly configured -I directories for unreadable / permission errors.
    for (const auto& incDir : options_.includeDirectories) {
        if (options_.isCancelled()) { cancelled = true; break; }
        std::error_code stEc;
        const auto st = std::filesystem::status(incDir, stEc);
        if (stEc) {
            const std::string msg = "无法访问包含目录 (-I) " + core::pathToUtf8(incDir) + "：" + stEc.message();
            inputErrors.push_back(msg);
            discoveryReasons.push_back(CompletenessReason{
                "include_directory_unreadable", "discovery", core::pathToGenericUtf8(incDir), msg
            });
            continue;
        }
        if (std::filesystem::is_directory(st)) {
            std::error_code dirEc;
            std::filesystem::directory_iterator dit(incDir, dirEc);
            if (dirEc) {
                const std::string msg = "无法读取包含目录 (-I) " + core::pathToUtf8(incDir) + "：" + dirEc.message();
                inputErrors.push_back(msg);
                discoveryReasons.push_back(CompletenessReason{
                    "include_directory_unreadable", "discovery", core::pathToGenericUtf8(incDir), msg
                });
            }
        }
    }

    // M3-B02: Explicit recursive directory discovery WITHOUT skip_permission_denied so
    // unreadable subdirs, iteration failures, or vanished entries are NEVER silently skipped!
    auto scanDirStrictly = [&](const std::filesystem::path& rootDir,
                               std::vector<std::filesystem::path>& outFiles) {
        std::vector<std::filesystem::path> dirStack{rootDir};
        while (!dirStack.empty()) {
            if (options_.isCancelled()) { cancelled = true; return; }
            const auto curDir = std::move(dirStack.back());
            dirStack.pop_back();
            std::error_code openEc;
            std::filesystem::directory_iterator it(curDir, openEc);
            if (openEc) {
                const std::string msg = "无法读取工程目录 " + core::pathToUtf8(curDir) + "：" + openEc.message();
                inputErrors.push_back(msg);
                discoveryReasons.push_back(CompletenessReason{
                    "input_directory_unreadable", "discovery", core::pathToGenericUtf8(curDir), msg
                });
                continue;
            }
            const std::filesystem::directory_iterator end;
            while (it != end) {
                if (options_.isCancelled()) { cancelled = true; return; }
                const auto entryPath = it->path();
                std::error_code symEc;
                const auto symSt = it->symlink_status(symEc);
                if (symEc) {
                    const std::string msg = "扫描目录项状态失败 " + core::pathToUtf8(entryPath) + "：" + symEc.message();
                    inputErrors.push_back(msg);
                    discoveryReasons.push_back(CompletenessReason{
                        "input_discovery_error", "discovery", core::pathToGenericUtf8(entryPath), msg
                    });
                } else if (std::filesystem::is_directory(symSt)) {
                    dirStack.push_back(entryPath);
                } else {
                    std::error_code stEc;
                    const auto st = it->status(stEc);
                    if (stEc) {
                        const std::string msg = "目录项在扫描中失效或不可访问 " + core::pathToUtf8(entryPath) + "：" + stEc.message();
                        inputErrors.push_back(msg);
                        discoveryReasons.push_back(CompletenessReason{
                            "input_discovery_error", "discovery", core::pathToGenericUtf8(entryPath), msg
                        });
                    } else if (std::filesystem::is_regular_file(st) &&
                               languageFromPath(entryPath) != core::HdlLanguage::Unknown &&
                               !matchesExclude(entryPath, options_)) {
                        outFiles.push_back(entryPath);
                    }
                }
                std::error_code incEc;
                it.increment(incEc);
                if (incEc) {
                    const std::string msg = "遍历目录失败 " + core::pathToUtf8(curDir) + "：" + incEc.message();
                    inputErrors.push_back(msg);
                    discoveryReasons.push_back(CompletenessReason{
                        "input_discovery_error", "discovery", core::pathToGenericUtf8(curDir), msg
                    });
                    break;
                }
            }
        }
    };

    for (const auto& input : inputs) {
        if (options_.isCancelled()) { cancelled = true; break; }
        std::error_code error;
        const auto st = std::filesystem::status(input, error);
        if (!error && std::filesystem::is_regular_file(st)) {
            if (languageFromPath(input) != core::HdlLanguage::Unknown && !matchesExclude(input, options_)) {
                appendFile(input);
            }
        } else if (!error && std::filesystem::is_directory(st)) {
            std::vector<std::filesystem::path> directoryFiles;
            scanDirStrictly(input, directoryFiles);
            // Directory enumeration is deterministic; explicit roots/file-list
            // order must remain intact because source macros persist by order.
            std::ranges::sort(directoryFiles);
            for(const auto& file:directoryFiles) appendFile(file);
        } else {
            const std::string msg = "Input does not exist or is not readable: " + core::pathToUtf8(input) +
                (error ? (" (" + error.message() + ")") : "");
            inputErrors.push_back(msg);
            discoveryReasons.push_back(CompletenessReason{
                "input_directory_unreadable", "discovery", core::pathToGenericUtf8(input), msg
            });
        }
    }
    std::vector<core::SourceFile> sources;
    sources.reserve(files.size());
    for (const auto& file : files) {
        if (options_.isCancelled()) { cancelled = true; break; }
        std::ifstream stream(file, std::ios::binary);
        if (!stream) {
            const std::string msg = "Cannot read HDL file: " + core::pathToUtf8(file);
            inputErrors.push_back(msg);
            discoveryReasons.push_back(CompletenessReason{
                "file_read_failed", "discovery", core::pathToGenericUtf8(file), msg
            });
            continue;
        }
        std::ostringstream buffer;
        buffer << stream.rdbuf();
        if (stream.bad()) {
            const std::string msg = "I/O error while reading HDL file: " + core::pathToUtf8(file);
            inputErrors.push_back(msg);
            discoveryReasons.push_back(CompletenessReason{
                "file_read_failed", "discovery", core::pathToGenericUtf8(file), msg
            });
            continue;
        }
        sources.emplace_back(file, languageFromPath(file), buffer.str());
    }

    if (cancelled) {
        AnalysisResult cancelledRes;
        cancelledRes.standardId = options_.standardId;
        cancelledRes.projectRoot = computeEffectiveProjectRoot(options_, inputs, sources);
        cancelledRes.countOnlyScope = options_.countOnly;
        cancelledRes.cancelled = true;
        cancelledRes.errors = std::move(inputErrors);
        cancelledRes.recordedReasons = std::move(discoveryReasons);
        cancelledRes.completeness = reduceAnalysisCompleteness(cancelledRes, options_);
        return cancelledRes;
    }

    auto combined = analyzeSources(sources);
    combined.projectRoot = computeEffectiveProjectRoot(options_, inputs, sources);
    combined.errors.insert(combined.errors.end(),
                           std::make_move_iterator(inputErrors.begin()),
                           std::make_move_iterator(inputErrors.end()));
    combined.recordedReasons.insert(combined.recordedReasons.end(),
                                    std::make_move_iterator(discoveryReasons.begin()),
                                    std::make_move_iterator(discoveryReasons.end()));
    combined.completeness = reduceAnalysisCompleteness(combined, options_);
    return combined;
}

AnalysisResult Analyzer::analyzeSources(const std::vector<core::SourceFile>& sources) const {
    using Clock = std::chrono::steady_clock;
    const auto elapsedMs = [](Clock::time_point start, Clock::time_point end) {
        return std::chrono::duration<double, std::milli>(end - start).count();
    };
    const auto tTotalStart = Clock::now();
    parser::ParseCacheScope parseCache;
    AnalysisResult combined;
    combined.severityOverrides = options_.severityOverrides;
    combined.verilogHeaderPolicy = options_.verilogHeaderPolicy;
    combined.verilogKeywordPolicy = options_.verilogKeywordPolicy;
    combined.powerOnPolicy = options_.powerOnPolicy;
    combined.standardId = options_.standardId;
    combined.mandatoryOnly = options_.mandatoryOnly;
    combined.disabledRules = options_.disabledRules;
    combined.countOnlyScope = options_.countOnly;
    combined.projectRoot = computeEffectiveProjectRoot(options_, {}, sources);
    if (options_.isCancelled()) {
        combined.cancelled = true;
        combined.timings.totalMs = elapsedMs(tTotalStart, Clock::now());
        combined.completeness = reduceAnalysisCompleteness(combined, options_);
        return combined;
    }
    const auto tPreprocStart = Clock::now();
    options_.reportActiveStage(1); // Preprocess
    const auto frontendInputs=prepareFrontendInputs(sources,options_);
    const auto tPreprocEnd = Clock::now();
    combined.timings.preprocessMs = elapsedMs(tPreprocStart, tPreprocEnd);
    options_.reportActiveStage(2); // ParseAndFileRules
    std::vector<const parser::FrontendPreprocessorResult*> frontendViews;
    frontendViews.reserve(sources.size());
    {
        std::set<std::string> seenIncludes;
        for (const auto& input : frontendInputs) {
            frontendViews.push_back(input ? &*input : nullptr);
            if (input) {
                for (const auto& incSrc : input->includedSources) {
                    const auto& rawInc = incSrc.path();
                    const auto key = core::pathToGenericUtf8(rawInc);
                    if (!key.empty() && seenIncludes.insert(key).second) {
                        combined.resolvedIncludes.push_back(rawInc);
                    }
                }
            }
        }
    }
    std::vector<parser::DesignUnitInfo> sourceBoundStructure;
    std::vector<core::SourceFile> preprocessedVhdlSources;
    struct PerFileWork {
        AnalysisResult result;
        std::vector<parser::DesignUnitInfo> bound;
        std::optional<core::SourceFile> preprocessedVhdl;
        bool cacheHit{false};
        bool cacheMiss{false};
    };
    const auto projectVhdlTypeCtx = options_.countOnly
        ? parser::VhdlProjectTypeContext{}
        : parser::collectVhdlProjectTypeContext(sources);
    const auto* projectVhdlTypeCtxPtr =
        (projectVhdlTypeCtx.intConstants.empty() && projectVhdlTypeCtx.recordTypes.empty())
            ? nullptr
            : &projectVhdlTypeCtx;
    const auto tParseStart = Clock::now();
    const auto runOneFile = [&](std::size_t index, PerFileWork& slot) {
        const auto& source = sources[index];
        const bool canCache = options_.enableIncrementalCache && !options_.countOnly && !projectVhdlTypeCtxPtr;
        std::uint64_t cacheKey = 0;
        if (canCache) {
            cacheKey = computeFileCacheKey(source, options_, frontendViews[index], index);
            if (auto cached = IncrementalAnalysisCache::global().lookup(source.path(), cacheKey)) {
                slot.result = std::move(cached->result);
                slot.bound = std::move(cached->bound);
                slot.preprocessedVhdl = std::move(cached->preprocessedVhdl);
                slot.cacheHit = true;
                return;
            }
            slot.cacheMiss = true;
        }
        if (options_.isCancelled()) return;
        slot.result = analyzeSourceImpl(source, false, frontendViews[index], &slot.bound, index,
                                        projectVhdlTypeCtxPtr);
        if (!options_.countOnly && source.language() == core::HdlLanguage::Vhdl) {
            slot.preprocessedVhdl.emplace(
                parser::preprocess(source, {options_.includeDirectories, options_.defines}).source);
        }
        // M3-B04: Never cache failed, errored, or incomplete per-file results in IncrementalAnalysisCache!
        const bool fileCleanForCache =
            slot.result.errors.empty() &&
            slot.result.recordedReasons.empty() &&
            !slot.result.cancelled &&
            slot.result.filesAnalyzed > 0;
        if (canCache && fileCleanForCache) {
            IncrementalAnalysisCache::global().store(source.path(), cacheKey,
                CachedFileAnalysis{slot.result, slot.bound, slot.preprocessedVhdl});
        }
    };

    std::vector<PerFileWork> perFile(sources.size());
    unsigned hwThreads = std::max(1u, std::thread::hardware_concurrency());
    if (const char* envThreads = std::getenv("FPGA_ANALYZER_THREADS"); envThreads && *envThreads) {
        char* endPtr = nullptr;
        const long parsed = std::strtol(envThreads, &endPtr, 10);
        if (endPtr != envThreads && parsed >= 1) {
            hwThreads = std::min<unsigned>(hwThreads, static_cast<unsigned>(parsed));
        }
    }
    const std::size_t workerCount = std::min<std::size_t>(sources.size(), hwThreads);
    if (workerCount >= 2) {
        std::atomic<std::size_t> nextIndex{0};
        std::vector<std::thread> workers;
        workers.reserve(workerCount);
        for (std::size_t w = 0; w < workerCount; ++w) {
            workers.emplace_back([&] {
                parser::ParseCacheScope workerCache;
                for (;;) {
                    if (options_.isCancelled()) break;
                    const auto idx = nextIndex.fetch_add(1, std::memory_order_relaxed);
                    if (idx >= sources.size()) break;
                    try {
                        runOneFile(idx, perFile[idx]);
                    } catch (const std::exception& ex) {
                        const std::string msg = std::string("分析文件时发生内部异常: ") + ex.what();
                        perFile[idx].result.errors.push_back(msg);
                        perFile[idx].result.recordedReasons.push_back(CompletenessReason{
                            "worker_exception", "parse", core::pathToGenericUtf8(sources[idx].path()), msg
                        });
                    } catch (...) {
                        const std::string msg = "分析文件时发生未知内部异常。";
                        perFile[idx].result.errors.push_back(msg);
                        perFile[idx].result.recordedReasons.push_back(CompletenessReason{
                            "worker_exception", "parse", core::pathToGenericUtf8(sources[idx].path()), msg
                        });
                    }
                }
            });
        }
        for (auto& t : workers) t.join();
    } else {
        for (std::size_t index = 0; index < sources.size(); ++index) {
            if (options_.isCancelled()) break;
            try {
                runOneFile(index, perFile[index]);
            } catch (const std::exception& ex) {
                const std::string msg = std::string("分析文件时发生内部异常: ") + ex.what();
                perFile[index].result.errors.push_back(msg);
                perFile[index].result.recordedReasons.push_back(CompletenessReason{
                    "worker_exception", "parse", core::pathToGenericUtf8(sources[index].path()), msg
                });
            } catch (...) {
                const std::string msg = "分析文件时发生未知内部异常。";
                perFile[index].result.errors.push_back(msg);
                perFile[index].result.recordedReasons.push_back(CompletenessReason{
                    "worker_exception", "parse", core::pathToGenericUtf8(sources[index].path()), msg
                });
            }
        }
    }

    for (std::size_t index = 0; index < sources.size(); ++index) {
        auto& result = perFile[index].result;
        combined.filesAnalyzed += result.filesAnalyzed;
        for (const auto& file : result.lineStatistics.files) combined.lineStatistics.append(file);
        combined.sourceSnapshots.insert(combined.sourceSnapshots.end(),
            result.sourceSnapshots.begin(), result.sourceSnapshots.end());
        combined.designUnits += result.designUnits;
        combined.structure.insert(combined.structure.end(),
                                  std::make_move_iterator(result.structure.begin()),
                                  std::make_move_iterator(result.structure.end()));
        combined.violations.insert(combined.violations.end(),
                                   std::make_move_iterator(result.violations.begin()),
                                   std::make_move_iterator(result.violations.end()));
        combined.errors.insert(combined.errors.end(),
                               std::make_move_iterator(result.errors.begin()),
                               std::make_move_iterator(result.errors.end()));
        combined.recordedReasons.insert(combined.recordedReasons.end(),
                                        std::make_move_iterator(result.recordedReasons.begin()),
                                        std::make_move_iterator(result.recordedReasons.end()));
        combined.suppressedViolations += result.suppressedViolations;
        if (perFile[index].cacheHit) ++combined.cacheHits;
        if (perFile[index].cacheMiss) ++combined.cacheMisses;
        sourceBoundStructure.insert(sourceBoundStructure.end(),
                                    std::make_move_iterator(perFile[index].bound.begin()),
                                    std::make_move_iterator(perFile[index].bound.end()));
        if (perFile[index].preprocessedVhdl) {
            preprocessedVhdlSources.push_back(std::move(*perFile[index].preprocessedVhdl));
        }
    }
    combined.timings.parseAndFileRulesMs = elapsedMs(tParseStart, Clock::now());
    if (options_.isCancelled()) {
        combined.cancelled = true;
        combined.timings.totalMs = elapsedMs(tTotalStart, Clock::now());
        combined.completeness = reduceAnalysisCompleteness(combined, options_);
        return combined;
    }
    if (options_.countOnly) {
        combined.timings.totalMs = elapsedMs(tTotalStart, Clock::now());
        combined.completeness = reduceAnalysisCompleteness(combined, options_);
        return combined;
    }
    for (const auto& source : preprocessedVhdlSources) {
        for (auto& timing : parser::extractTimingInfo(source)) {
            mergeTimingInfo(combined, std::move(timing));
        }
    }
    project::ConstraintModel projectConstraints;
    const project::ConstraintModel* projectConstraintsPtr = nullptr;
    if (!options_.constraintFiles.empty()) {
        projectConstraints = project::loadConstraintFiles(options_.constraintFiles);
        for (const auto& ce : projectConstraints.errors) {
            combined.errors.push_back(ce);
            combined.recordedReasons.push_back(CompletenessReason{
                "constraint_load_failed", "preprocess", "constraints", ce
            });
        }
        if (!projectConstraints.empty()) projectConstraintsPtr = &projectConstraints;
    }
    analyzeTimingConsistency(combined);
    analyzeUnusedAsynchronousResets(combined);
    analyzeMultipleClocksPerProcess(combined);
    analyzeDirectClockDomainCrossings(combined, projectConstraintsPtr);
    analyzeResetDomainCrossings(combined);
    for (const auto& issue :
         parser::analyzeUnusedVhdlGenerics(preprocessedVhdlSources)) {
        const auto definition = findRule(issue.ruleId);
        const auto severity = definition ? definition->severity : Severity::Warning;
        addViolation(combined, issue.ruleId, severity, issue.message,
                     issue.description, issue.recommendation, issue.location.file,
                     issue.location.line, issue.location.column, issue.designUnit,
                     issue.signal);
    }
    combined.designUnits = combined.structure.size();
    analyzeStructure(combined, options_);
    analyzeHierarchicalClockDomainCrossings(combined, projectConstraintsPtr);
    // Resolve the physical-source adapter model in the same project scope;
    // these binding facts are separate from its discarded generic findings.
    AnalysisResult boundProject;
    boundProject.structure=std::move(sourceBoundStructure);
    analyzeStructure(boundProject,options_);
    applySeverityOverrides(combined, options_);
    const auto waiverViews=waiverInputViews(sources,frontendViews);
    filterViolations(combined,waiverViews,options_);
    if (options_.isCancelled()) {
        combined.cancelled = true;
        combined.timings.totalMs = elapsedMs(tTotalStart, Clock::now());
        combined.completeness = reduceAnalysisCompleteness(combined, options_);
        return combined;
    }
    // M3C-P1-04: When Yosys L2 cache is active in normal mode, overlap the read-only L2 cache
    // verification + RTLIL JSON netlist precomputation concurrently with standard rule evaluation.
    // Never spawns Yosys, never acquires blocking locks, and merges findings strictly after
    // applyStandardProfile finishes in exact sequential order.
    const bool overlapYosysL2 =
        options_.enableYosysBackend &&
        options_.yosysCacheDir.has_value() &&
        !options_.disableYosysCache &&
        !options_.refreshYosysCache &&
        !options_.isCancelled();
    const bool hasVerilogModulesInStructure = overlapYosysL2 && std::any_of(
        combined.structure.begin(), combined.structure.end(),
        [](const parser::DesignUnitInfo& u) {
            return u.kind == parser::DesignUnitKind::VerilogModule;
        });
    std::optional<YosysPrecomputedL2Hit> precomputedYosysHit;
    std::thread yosysPrecomputeThread;
    if (overlapYosysL2) {
        yosysPrecomputeThread = std::thread([&] {
            precomputedYosysHit = tryPrecomputeYosysL2Hit(
                sources, options_, hasVerilogModulesInStructure);
        });
    }
    struct YosysThreadGuard {
        std::thread& t;
        ~YosysThreadGuard() { if (t.joinable()) t.join(); }
    } yosysGuard{yosysPrecomputeThread};

    options_.reportActiveStage(3); // StandardRules
    const auto tStdStart = Clock::now();
    applyStandardProfile(combined,sources,options_,frontendViews,std::move(boundProject.structure));
    combined.timings.standardRulesMs = elapsedMs(tStdStart, Clock::now());
    combined.rulesStageExecuted = true;
    if (options_.standardId.empty()) {
        populateGenericVisualSummaries(sources, projectConstraintsPtr, combined);
    }
    if (yosysPrecomputeThread.joinable()) {
        yosysPrecomputeThread.join();
    }
    if (options_.enableYosysBackend) {
        options_.reportActiveStage(4); // Yosys
        combined.yosysBackendRequested = true;
        const auto tYosysStart = Clock::now();
        YosysBackendReport yosysReport;
        if (precomputedYosysHit && !options_.isCancelled()) {
            const double preMs = precomputedYosysHit->precomputeElapsedMs;
            yosysReport = finalizeYosysPrecomputedL2Hit(
                std::move(*precomputedYosysHit), options_, combined);
            combined.timings.yosysMs = preMs + elapsedMs(tYosysStart, Clock::now());
        } else {
            yosysReport = runYosysNetlistEnhancement(sources, options_, combined);
            combined.timings.yosysMs = elapsedMs(tYosysStart, Clock::now());
        }
        combined.timings.yosysPrepareMs = yosysReport.prepareMs;
        combined.timings.yosysProcessMs = yosysReport.processMs;
        combined.timings.yosysReadJsonMs = yosysReport.readJsonMs;
        combined.timings.yosysParseJsonMs = yosysReport.parseJsonMs;
        combined.timings.yosysNetlistMs = yosysReport.netlistMs;
        combined.timings.yosysCleanupMs = yosysReport.cleanupMs;
        combined.timings.yosysCacheLookupMs = yosysReport.cacheTelemetry.lookupMs;
        combined.timings.yosysCacheDepVerifyMs = yosysReport.cacheTelemetry.depVerifyMs;
        combined.timings.yosysCacheHashMs = yosysReport.cacheTelemetry.hashMs;
        combined.timings.yosysCacheLockWaitMs = yosysReport.cacheTelemetry.lockWaitMs;
        combined.timings.yosysCacheReadMs = yosysReport.cacheTelemetry.readMs;
        combined.timings.yosysCacheWriteMs = yosysReport.cacheTelemetry.writeMs;
        combined.timings.yosysJsonBytes = yosysReport.jsonBytes;
        combined.timings.yosysCacheHit = yosysReport.cacheHit;
        combined.yosysBackendExecuted = yosysReport.executed;
        combined.yosysTimedOut = yosysReport.timedOut;
        combined.yosysCancelled = yosysReport.cancelled;
        combined.yosysSrcIdentityUnverified = yosysReport.srcIdentityUnverified;
        combined.yosysFailureCode = yosysReport.failureCode;
        if (yosysReport.cancelled) {
            combined.yosysBackendState = "cancelled";
            combined.cancelled = true;
        } else if (!yosysReport.available) {
            combined.yosysBackendState = "unavailable";
        } else if (yosysReport.skipped) {
            combined.yosysBackendState = "skipped";
        } else if (yosysReport.executed && yosysReport.srcIdentityUnverified) {
            combined.yosysBackendState = "partial";
        } else if (yosysReport.executed) {
            combined.yosysBackendState = "succeeded";
        } else {
            combined.yosysBackendState = "failed";
        }
        combined.yosysBackendStatus = yosysReport.statusMessage;
        combined.yosysNetlistSource = yosysReport.netlistSource;
        combined.yosysProcessSpawned = yosysReport.processSpawned;
        combined.yosysParseStatus = yosysReport.parseStatus;
        combined.yosysAnalysisStatus = yosysReport.analysisStatus;
        combined.yosysCache = yosysReport.cacheTelemetry;
        combined.yosysDepFileEvidenceComplete = yosysReport.depFileEvidenceComplete;
        if (!yosysReport.resolvedDependencies.empty()) {
            std::set<std::string> seenAsset;
            for (const auto& existing : combined.resolvedAssetFiles) {
                seenAsset.insert(core::pathToGenericUtf8(existing));
            }
            for (const auto& dep : yosysReport.resolvedDependencies) {
                const auto key = core::pathToGenericUtf8(dep);
                if (!key.empty() && seenAsset.insert(key).second) {
                    combined.resolvedAssetFiles.push_back(dep);
                }
            }
        }
    }
    // M3-B-R01 / M3-B-R-F01: Also discover direct/nested/macro-expanded Verilog includes &
    // literal/parameter/localparam/override/concat $readmemh/$readmemb ROM/init files even when Yosys is disabled.
    {
        bool anyReadmem = false;
        std::vector<std::filesystem::path> allVerilogPaths;
        std::vector<std::filesystem::path> directiveVerilogPaths;
        for (const auto& src : sources) {
            if (src.language() == core::HdlLanguage::Verilog ||
                src.language() == core::HdlLanguage::SystemVerilog) {
                allVerilogPaths.push_back(src.path());
                const bool hasRm = (src.content().find("$readmem") != std::string::npos);
                if (hasRm) anyReadmem = true;
                if (hasRm || src.content().find('`') != std::string::npos) {
                    directiveVerilogPaths.push_back(src.path());
                }
            }
        }
        const auto& verilogPaths = anyReadmem ? allVerilogPaths : directiveVerilogPaths;
        if (!verilogPaths.empty()) {
            std::error_code cwdEc;
            const auto invocationCwd = std::filesystem::current_path(cwdEc);
            const auto disc = discoverVerilogDependencies(
                verilogPaths, options_.includeDirectories, options_.defines, invocationCwd, 256,
                /*alsoDiscoverSourceDirResources=*/true);
            if (disc.incomplete) {
                combined.dependencyDiscoveryIncomplete = true;
                if (combined.dependencyDiscoveryIncompleteReason.empty()) {
                    combined.dependencyDiscoveryIncompleteReason = disc.incompleteReason;
                }
            }
            std::set<std::string> seenAsset;
            for (const auto& existing : combined.resolvedAssetFiles) {
                seenAsset.insert(core::pathToGenericUtf8(existing));
            }
            for (const auto& dep : disc.dependencies) {
                const auto key = core::pathToGenericUtf8(dep);
                if (!key.empty() && seenAsset.insert(key).second) {
                    combined.resolvedAssetFiles.push_back(dep);
                }
            }
        }
    }
    if (options_.isCancelled()) {
        combined.cancelled = true;
    }
    filterCommentedCodeViolations(combined, sources);
    applyPostStandardFilters(combined, options_);
    // M2-02: Precompute exact std::filesystem::path order ranks once over unique paths
    // so sorting 10k-100k+ violations never invokes PathParser::increment() per comparison.
    {
        std::unordered_map<std::filesystem::path::string_type, std::uint32_t> pathToRank;
        std::vector<std::filesystem::path> uniquePaths;
        uniquePaths.reserve(sources.size() * 2 + 16);
        for (const auto& v : combined.violations) {
            if (pathToRank.try_emplace(v.file.native(), 0U).second) {
                uniquePaths.push_back(v.file);
            }
        }
        std::sort(uniquePaths.begin(), uniquePaths.end());
        // Assign the SAME rank to paths equivalent under std::filesystem::path::operator<
        // (e.g., Windows '/' vs '\' separators for the same file) so violations within one file
        // always sort strictly by (line, column, ruleId) identically across Windows and POSIX.
        std::uint32_t currentRank = 0;
        for (std::uint32_t r = 0; r < uniquePaths.size(); ++r) {
            if (r > 0 && uniquePaths[r - 1] < uniquePaths[r]) {
                ++currentRank;
            }
            pathToRank[uniquePaths[r].native()] = currentRank;
        }
        struct SortRec {
            std::uint32_t idx;
            std::uint32_t fileRank;
        };
        std::vector<SortRec> order;
        order.reserve(combined.violations.size());
        for (std::uint32_t i = 0; i < combined.violations.size(); ++i) {
            order.push_back({i, pathToRank.find(combined.violations[i].file.native())->second});
        }
        std::stable_sort(order.begin(), order.end(), [&](const SortRec& a, const SortRec& b) {
            if (a.fileRank != b.fileRank) return a.fileRank < b.fileRank;
            const auto& va = combined.violations[a.idx];
            const auto& vb = combined.violations[b.idx];
            if (va.line != vb.line) return va.line < vb.line;
            if (va.column != vb.column) return va.column < vb.column;
            return va.ruleId < vb.ruleId;
        });
        std::vector<Violation> sorted;
        sorted.reserve(combined.violations.size());
        for (const auto& rec : order) {
            sorted.push_back(std::move(combined.violations[rec.idx]));
        }
        combined.violations = std::move(sorted);
    }
    combined.timings.totalMs = elapsedMs(tTotalStart, Clock::now());
    combined.completeness = reduceAnalysisCompleteness(combined, options_);
    return combined;
}

design::DesignDatabase Analyzer::buildDesignDatabase(const AnalysisResult& result) {
    design::DesignDatabase database;
    for (const auto& unit : result.structure) {
        design::Module module(unit.name, unit.location.file, unit.location);
        for (const auto& port : unit.ports) {
            const auto direction = port.direction == parser::PortDirection::Output
                ? design::PortDirection::Output
                : port.direction == parser::PortDirection::Inout
                    ? design::PortDirection::Inout
                    : design::PortDirection::Input;
            module.addPort({port.name, direction, 1, false, port.name, port.location});
        }
        for (const auto& param : unit.parameters) {
            module.addParameter({param.name, param.hasDefault ? "<default>" : "", std::nullopt, param.location});
        }
        for (const auto& inst : unit.instances) {
            module.addInstance({inst.name, inst.target, unit.name, inst.location});
        }
        for (const auto& clk : unit.clocks) {
            module.addClock({clk.signal, clk.signal, std::nullopt, clk.location});
        }
        for (const auto& rst : unit.resets) {
            module.addReset({rst.signal, rst.signal, rst.activeHigh, rst.asynchronous, rst.location});
        }
        std::map<std::string, design::Signal> signalMap;
        const auto getOrCreateSignal = [&](const std::string& name, const core::SourceLocation& loc) -> design::Signal& {
            auto found = signalMap.find(name);
            if (found == signalMap.end()) {
                found = signalMap.emplace(name,
                    design::Signal(name, 1, false, design::SignalType::Logic, unit.name, loc)).first;
            }
            return found->second;
        };
        for (const auto& port : unit.ports) {
            getOrCreateSignal(port.name, port.location);
        }
        for (const auto& scalar : unit.scalarSignals) {
            getOrCreateSignal(scalar, unit.location);
        }
        for (const auto& proc : unit.sequentialProcesses) {
            design::AlwaysBlock block;
            block.kind = design::AlwaysKind::Sequential;
            block.location = proc.location;
            block.sensitivityList.push_back(proc.clock);
            for (const auto& r : proc.resets) {
                if (r.asynchronous) block.sensitivityList.push_back(r.signal);
            }
            const auto dom = proc.clock + (proc.risingEdge ? ":rising" : ":falling");
            const std::optional<std::string> rstDom =
                proc.resets.empty() ? std::nullopt : std::optional<std::string>{proc.resets.front().signal};
            for (const auto& w : proc.writes) {
                block.assignments.push_back({w, "", false, proc.location});
                auto& sig = getOrCreateSignal(w, proc.location);
                sig.addDriver({"sequential", dom, proc.location});
                if (!sig.clockDomain()) sig.setClockDomain(dom);
                if (rstDom && !sig.resetDomain()) sig.setResetDomain(rstDom);
            }
            for (const auto& r : proc.reads) {
                auto& sig = getOrCreateSignal(r, proc.location);
                sig.addLoad({"sequential", dom, proc.location});
            }
            module.addAlwaysBlock(std::move(block));
        }
        for (auto& [name, sig] : signalMap) {
            static_cast<void>(name);
            module.addSignal(std::move(sig));
        }
        static_cast<void>(database.addModule(std::move(module)));
    }
    return database;
}

} // namespace fpga::analysis
