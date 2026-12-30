#include "parser/preprocessor.h"
#include "parser/frontend_preprocessor.h"
#include "parser/design_parser.h"
#include <unordered_set>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <unordered_map>

namespace fpga::parser {
namespace {

std::string trim(std::string text) {
    const auto notSpace = [](unsigned char character) { return !std::isspace(character); };
    const auto begin = std::ranges::find_if(text, notSpace);
    if (begin == text.end()) return {};
    const auto end = std::find_if(text.rbegin(), text.rend(), notSpace).base();
    return {begin, end};
}

std::pair<std::string, std::string> firstWord(std::string text) {
    text = trim(std::move(text));
    const auto split = std::ranges::find_if(text, [](unsigned char character) {
        return std::isspace(character);
    });
    if (split == text.end()) return {text, {}};
    return {std::string(text.begin(), split), trim(std::string(split, text.end()))};
}

std::string macroName(std::string definition) {
    auto [name, ignored] = firstWord(std::move(definition));
    static_cast<void>(ignored);
    const auto parameterList = name.find('(');
    if (parameterList != std::string::npos) name.erase(parameterList);
    return name;
}

std::optional<std::filesystem::path> resolveInclude(
    const std::filesystem::path& sourceFile, const std::string& requested,
    const PreprocessorOptions& options) {
    std::vector<std::filesystem::path> candidates;
    candidates.emplace_back(requested); // Retained frontend tries CWD before source parent.
    candidates.push_back(sourceFile.parent_path() / requested);
    for (const auto& directory : options.includeDirectories) {
        candidates.push_back(directory / requested);
    }
    for (const auto& candidate : candidates) {
        std::error_code error;
        if (std::filesystem::is_regular_file(candidate, error)) return candidate.lexically_normal();
    }
    return std::nullopt;
}

std::optional<std::string> includeName(const std::string& arguments) {
    const auto begin = arguments.find_first_of("\"<");
    if (begin == std::string::npos) return std::nullopt;
    const char close = arguments[begin] == '"' ? '"' : '>';
    const auto end = arguments.find(close, begin + 1);
    if (end == std::string::npos || end == begin + 1) return std::nullopt;
    return arguments.substr(begin + 1, end - begin - 1);
}

std::string blank(std::string line) {
    for (char& character : line) {
        if (character != '\r' && character != '\n') character = ' ';
    }
    return line;
}

struct ConditionalFrame {
    bool parentActive;
    bool branchTaken;
    core::SourceLocation location;
};

} // namespace

PreprocessorResult preprocess(const core::SourceFile& source,
                              const PreprocessorOptions& options,
                              const FrontendPreprocessorResult* validatedFrontend) {
    if (source.language() == core::HdlLanguage::Vhdl) {
        return {source, {}};
    }
    // Match the recovered default read_hdl/read_verilog branch. These are
    // ordinary definitions: source `undef and `resetall can remove them.
    std::unordered_map<std::string, std::string> macros{{"YOSYS","1"},{"SYNTHESIS","1"}};
    for (const auto& definition : options.defines) {
        const auto equals = definition.find('=');
        const auto name = macroName(definition.substr(0, equals));
        if (!name.empty()) {
            macros[name] = equals == std::string::npos ? "1" : definition.substr(equals + 1);
        }
    }
    if(validatedFrontend) {
        macros.clear();
        for(const auto& name:validatedFrontend->initialMacroNames) macros[name]="1";
    }
    std::unordered_set<std::size_t> directiveOffsets;
    std::unordered_set<std::size_t> physicalConditionalLines;
    const auto rawTokensPtr = tokenizeView(source);
    const auto& rawTokens = *rawTokensPtr;
    bool conditionalOnly=true;
    for (std::size_t i=0;i<rawTokens.size();++i) if(rawTokens[i].text=="`") {
        directiveOffsets.insert(rawTokens[i].offset);
        const auto name=i+1<rawTokens.size() ? rawTokens[i+1].text : std::string{};
        if(name=="ifdef" || name=="ifndef" || name=="elsif" || name=="else" || name=="endif") {
            physicalConditionalLines.insert(rawTokens[i].line);
        } else {
            conditionalOnly=false;
        }
    }
    std::map<std::size_t,std::vector<const FrontendConditionalDecision*>> decisions;
    if(validatedFrontend) {
        std::map<std::size_t,std::vector<const FrontendConditionalDecision*>> allByLine;
        for(const auto& item:validatedFrontend->conditionalDecisions)
            if(item.physical.file.lexically_normal()==source.path().lexically_normal())
                allByLine[item.physical.line].push_back(&item);
        for(auto& [ln, list] : allByLine) {
            if(physicalConditionalLines.contains(ln)) {
                decisions[ln] = std::move(list);
                continue;
            }
            // Non-physical-conditional line (e.g. macro invocation such as `FFLARNC(...) or `ASSERT(...)):
            // Only ignore if the macro-expanded conditional directives on this line are self-contained & balanced!
            // Unbalanced macro-generated conditionals (e.g. `define OPEN `ifdef FOO) MUST remain in `decisions`.
            int bal = 0;
            bool selfContainedBalanced = true;
            for(const auto* dec : list) {
                if(dec->directive == "ifdef" || dec->directive == "ifndef") ++bal;
                else if(dec->directive == "endif") {
                    if(--bal < 0) { selfContainedBalanced = false; break; }
                } else if(dec->directive == "else" || dec->directive == "elsif") {
                    if(bal <= 0) { selfContainedBalanced = false; break; }
                }
            }
            if(!selfContainedBalanced || bal != 0) {
                decisions[ln] = std::move(list);
            }
        }
    }
    bool projectionUnproved=false;
    bool frontendIncludeValidation=false;
    std::vector<PreprocessorIssue> issues;
    std::vector<ConditionalFrame> conditionals;
    bool active = true;
    std::string output;
    const auto& content = source.content();
    std::size_t offset = 0;
    std::size_t lineNumber = 1;
    while (offset < content.size()) {
        const auto newline = content.find('\n', offset);
        const auto length = newline == std::string::npos ? content.size() - offset : newline - offset + 1;
        auto line = content.substr(offset, length);
        const auto first = line.find_first_not_of(" \t\r");
        const bool directiveLine = first != std::string::npos && line[first] == '`' &&
            directiveOffsets.contains(offset+first);
        if (!directiveLine) {
            output += active ? line : blank(std::move(line));
            offset += length;
            ++lineNumber;
            continue;
        }

        auto [directive, arguments] = firstWord(line.substr(first + 1));
        const auto location = core::SourceLocation{source.path(), lineNumber, first + 1, offset + first};
        if (directive == "ifdef" || directive == "ifndef") {
            const auto name = macroName(arguments);
            const bool defined = macros.contains(name);
            const bool condition = directive == "ifdef" ? defined : !defined;
            conditionals.push_back({active, condition, location});
            active = active && condition;
        } else if (directive == "elsif") {
            if (conditionals.empty()) {
                issues.push_back({"PP-UNEXPECTED-DIRECTIVE",
                                  "`elsif has no matching `ifdef or `ifndef", location});
            } else {
                auto& frame = conditionals.back();
                const bool condition = macros.contains(macroName(arguments));
                active = frame.parentActive && !frame.branchTaken && condition;
                frame.branchTaken = frame.branchTaken || condition;
            }
        } else if (directive == "else") {
            if (conditionals.empty()) {
                issues.push_back({"PP-UNEXPECTED-DIRECTIVE",
                                  "`else has no matching `ifdef or `ifndef", location});
            } else {
                auto& frame = conditionals.back();
                active = frame.parentActive && !frame.branchTaken;
                frame.branchTaken = true;
            }
        } else if (directive == "endif") {
            if (conditionals.empty()) {
                issues.push_back({"PP-UNEXPECTED-DIRECTIVE",
                                  "`endif has no matching `ifdef or `ifndef", location});
            } else {
                active = conditionals.back().parentActive;
                conditionals.pop_back();
            }
        } else if (active && directive == "define") {
            const auto name = macroName(arguments);
            if (name.empty()) {
                issues.push_back({"PP-INVALID-DIRECTIVE", "`define requires a macro name", location});
            } else {
                macros[name] = arguments;
            }
        } else if (active && directive == "undef") {
            macros.erase(macroName(arguments));
        } else if (active && directive == "resetall") {
            macros.clear();
        } else if (active && directive == "include" && arguments.find('`')!=std::string::npos) {
            // Function/default/quoted include macros require the real token
            // expansion engine. Do not mislabel a valid macro as a bad path.
            frontendIncludeValidation=true;
        } else if (active && directive == "include") {
            const auto requested = includeName(arguments);
            if (!requested) {
                issues.push_back({"PP-INVALID-DIRECTIVE",
                                  "`include requires a quoted or angle-bracket file name", location});
            } else if (!resolveInclude(source.path(), *requested, options)) {
                issues.push_back({"PP-INCLUDE-NOT-FOUND",
                                  "Included file was not found: " + *requested, location});
            }
        }
        if(validatedFrontend && (directive=="ifdef" || directive=="ifndef" ||
            directive=="elsif" || directive=="else" || directive=="endif")) {
            const auto found=decisions.find(lineNumber);
            if(found!=decisions.end() && !found->second.empty()) {
                bool allMatch = true;
                const bool agreedActive = found->second.front()->active;
                for (const auto* dec : found->second) {
                    if (dec->directive != directive || dec->active != agreedActive) {
                        allMatch = false;
                        break;
                    }
                }
                if (allMatch) {
                    active = agreedActive;
                    decisions.erase(found);
                } else {
                    projectionUnproved = true;
                }
            } else {
                projectionUnproved = true;
            }
        }
        output += blank(std::move(line));
        offset += length;
        ++lineNumber;
    }
    for (const auto& frame : conditionals) {
        issues.push_back({"PP-UNCLOSED-CONDITIONAL",
                          "Conditional compilation block has no matching `endif", frame.location});
    }
    if (validatedFrontend) {
        // Native expansion is authoritative for directive/include validity;
        // do not run an isolated second engine with a different macro cache.
        std::vector<PreprocessorIssue> physicalConditionalIssues;
        if(!validatedFrontend->issues.empty() && conditionalOnly)
            for(const auto& item:issues)
                if(item.ruleId=="PP-UNEXPECTED-DIRECTIVE" || item.ruleId=="PP-UNCLOSED-CONDITIONAL")
                    physicalConditionalIssues.push_back(item);
        issues=validatedFrontend->issues;
        issues.insert(issues.end(),physicalConditionalIssues.begin(),physicalConditionalIssues.end());
        if(issues.empty() && (projectionUnproved || !decisions.empty())) {
            issues.push_back({"PP-FRONTEND-DIRECTIVE",
                "部分规则的条件编译位置无法可靠对应原文件，请复核相关规则结果。",{source.path(),0,1,0}});
            output=blank(std::move(output));
        }
    } else if (frontendIncludeValidation) {
        const auto expanded=expandFrontendSource(source,options);
        issues.insert(issues.end(),expanded.issues.begin(),expanded.issues.end());
    }
    return {core::SourceFile(source.path(), source.language(), std::move(output)),
            std::move(issues)};
}

} // namespace fpga::parser
