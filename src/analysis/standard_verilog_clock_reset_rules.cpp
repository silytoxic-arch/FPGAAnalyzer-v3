#include "analysis/standard_evaluator_internal.h"
#include "analysis/comment_filter.h"

#include "analysis/verilog_hierarchy_lines.h"
#include "parser/semantic_analyzer.h"
#include "analysis/verilog_constant_expression.h"
#include "analysis/verilog_condition_expression.h"
#include "analysis/native_verilog_integer.h"
#include "analysis/native_verilog_literal_states.h"
#include "analysis/verilog_function_checks.h"
#include "analysis/unknown_arithmetic.h"
#include "analysis/verilog_unknown_relation.h"
#include "analysis/default_assignment_unknown.h"
#include "analysis/verilog_tristate_mux.h"
#include "analysis/verilog_continuous_assignments.h"
#include "analysis/verilog_tristate_enable_graph.h"
#include "analysis/verilog_case_labels.h"
#include "analysis/native_comparison_bits.h"
#include "analysis/native_verilog_literal_bits.h"
#include "analysis/verilog_repeat_checks.h"
#include "analysis/function_recursion.h"
#include "analysis/verilog_index_checks.h"
#include "analysis/verilog_naming_declarations.h"
#include "analysis/vhdl_clock_control.h"
#include "analysis/vhdl_empty_statement.h"
#include "analysis/vhdl_fsm_model.h"
#include "analysis/verilog_naming_shape.h"
#include "analysis/verilog_name_length.h"
#include "analysis/verilog_power_names.h"
#include "analysis/verilog_global_assignment.h"
#include "analysis/verilog_function_return_width.h"
#include "analysis/verilog_task_argument_width.h"
#include "analysis/verilog_override_assignment.h"
#include "analysis/verilog_multiple_reset.h"
#include "analysis/verilog_sized_literal.h"
#include "analysis/verilog_fsm_state_count.h"
#include "analysis/verilog_gate_feedback.h"
#include "analysis/verilog_power_initialization.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cctype>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>

namespace fpga::analysis::eval_internal {
void checkTopLevelVerilogGlueLogic(AnalysisResult& result,
                                   const core::SourceFile& source,
                                   const std::vector<parser::HdlToken>& tokens,
                                   const AnalysisOptions& options) {
    const auto sameFileTop = [&](const auto& unit) {
        return unit.kind == parser::DesignUnitKind::VerilogModule && selectedTop(unit, options) &&
            unit.location.file.lexically_normal() == source.path().lexically_normal();
    };
    const std::set<std::string_view> declarationWords{
        "parameter", "localparam", "wire", "reg", "logic", "integer", "int",
        "genvar", "input", "output", "inout", "time", "real", "bit", "tri",
        "specparam", "typedef"
    };
    for (const auto& unit : result.structure) {
        if (!sameFileTop(unit)) continue;
        std::size_t module = tokens.size();
        for (std::size_t i = 0; i + 1 < tokens.size(); ++i) {
            if (tokens[i].text == "module" && tokens[i + 1].text == unit.name &&
                tokens[i + 1].line == unit.location.line) {
                module = i;
                break;
            }
        }
        if (module == tokens.size()) continue;
        auto moduleEnd = module + 2;
        while (moduleEnd < tokens.size() && tokens[moduleEnd].text != "endmodule") ++moduleEnd;

        const auto assignmentTarget = [&](std::size_t begin, std::size_t assignment) {
            auto cursor = assignment;
            while (cursor > begin) {
                if (tokens[cursor - 1].text == "]") {
                    int depth = 1;
                    --cursor;
                    while (cursor > begin && depth > 0) {
                        --cursor;
                        if (tokens[cursor].text == "]") ++depth;
                        else if (tokens[cursor].text == "[") --depth;
                    }
                    continue;
                }
                if (tokens[cursor - 1].text == "}") return std::string{};
                if (tokens[cursor - 1].kind == parser::HdlTokenKind::Identifier)
                    return tokens[cursor - 1].text;
                --cursor;
            }
            return std::string{};
        };
        const auto nativeMessage = [&](std::string_view target) {
            return "顶层" + unit.name + "包含胶连逻辑" + std::string(target);
        };

        std::vector<bool> continuous(tokens.size(), false);
        for (auto index = module + 2; index < moduleEnd; ++index) {
            if (tokens[index].text != "assign") continue;
            auto end = index + 1;
            int round = 0, square = 0, brace = 0;
            for (; end < moduleEnd; ++end) {
                const auto& text = tokens[end].text;
                if (text == "(") ++round;
                else if (text == ")") --round;
                else if (text == "[") ++square;
                else if (text == "]") --square;
                else if (text == "{") ++brace;
                else if (text == "}") --brace;
                if (round == 0 && square == 0 && brace == 0 && text == ";") break;
            }
            if (end == moduleEnd) continue;
            for (auto mark = index; mark <= end; ++mark) continuous[mark] = true;
            auto clauseBegin = index + 1;
            round = square = brace = 0;
            for (auto cursor = index + 1; cursor <= end; ++cursor) {
                const bool clauseEnd = cursor == end ||
                    (tokens[cursor].text == "," && round == 0 && square == 0 && brace == 0);
                if (clauseEnd) {
                    std::size_t equal = cursor;
                    int lhsRound = 0, lhsSquare = 0, lhsBrace = 0;
                    for (auto candidate = clauseBegin; candidate < cursor; ++candidate) {
                        const auto& text = tokens[candidate].text;
                        if (text == "(") ++lhsRound;
                        else if (text == ")") --lhsRound;
                        else if (text == "[") ++lhsSquare;
                        else if (text == "]") --lhsSquare;
                        else if (text == "{") ++lhsBrace;
                        else if (text == "}") --lhsBrace;
                        else if (lhsRound == 0 && lhsSquare == 0 && lhsBrace == 0 && text == "=") {
                            equal = candidate;
                            break;
                        }
                    }
                    if (equal != cursor && !nativeDirectIdentifierRhs(tokens, equal + 1, cursor)) {
                        const auto target = assignmentTarget(clauseBegin, equal);
                        emit(result, "GJB10157.5.3.3", source,
                             tokens[clauseBegin].line, 1, nativeMessage(target));
                    }
                    clauseBegin = cursor + 1;
                }
                if (cursor == end) break;
                const auto& text = tokens[cursor].text;
                if (text == "(") ++round;
                else if (text == ")") --round;
                else if (text == "[") ++square;
                else if (text == "]") --square;
                else if (text == "{") ++brace;
                else if (text == "}") --brace;
            }
            index = end;
        }

        auto segment = module + 2;
        int round = 0;
        for (auto index = module + 2; index < moduleEnd; ++index) {
            if (tokens[index].text == "(") ++round;
            else if (tokens[index].text == ")") --round;
            if (tokens[index].text != ";" || round != 0) continue;
            bool declaration = false;
            std::size_t assignment = tokens.size();
            int localRound = 0, square = 0, brace = 0;
            for (auto cursor = segment; cursor < index; ++cursor) {
                const auto& text = tokens[cursor].text;
                if (text == "(") ++localRound;
                else if (text == ")") --localRound;
                else if (text == "[") ++square;
                else if (text == "]") --square;
                else if (text == "{") ++brace;
                else if (text == "}") --brace;
                if (localRound == 0 && square == 0 && brace == 0 &&
                    declarationWords.contains(text)) declaration = true;
                if (!continuous[cursor] && localRound == 0 && square == 0 && brace == 0 &&
                    (text == "=" || text == "<=")) assignment = cursor;
            }
            if (!declaration && assignment != tokens.size()) {
                const auto target = assignmentTarget(segment, assignment);
                emit(result, "GJB10157.5.3.3", source,
                     tokens[assignment].line, 1, nativeMessage(target));
            }
            segment = index + 1;
        }
    }
}

void checkNonTopVerilogHierarchyLogic(AnalysisResult& result,
                                      const core::SourceFile& source,
                                      const std::vector<parser::HdlToken>& tokens,
                                      const AnalysisOptions& options,
                                      const parser::FrontendSourceView& view) {
    const std::set<std::string_view> declarationWords{
        "parameter", "localparam", "wire", "reg", "logic", "integer", "int",
        "genvar", "input", "output", "inout", "time", "real", "bit", "tri",
        "specparam", "typedef"
    };
    for (const auto& unit : result.structure) {
        if (unit.kind != parser::DesignUnitKind::VerilogModule || selectedTop(unit, options) ||
            unit.instances.empty() ||
            unit.location.file.lexically_normal() != source.path().lexically_normal()) continue;
        std::size_t module = tokens.size();
        for (std::size_t i = 0; i + 1 < tokens.size(); ++i) {
            if (tokens[i].text == "module" && tokens[i + 1].text == unit.name &&
                tokens[i + 1].line == unit.location.line) {
                module = i;
                break;
            }
        }
        if (module == tokens.size()) continue;
        auto moduleEnd = module + 2;
        while (moduleEnd < tokens.size() && tokens[moduleEnd].text != "endmodule") ++moduleEnd;

        detail::VerilogHierarchyLines nativeLines(source,tokens,module+2,moduleEnd,
            [&](std::size_t line){return view.report(line,1).line;});
        bool hasLogic = nativeLines.hasLogic;
        unsigned subprogramDepth = 0;
        for (auto index = module + 2; index < moduleEnd && !hasLogic; ++index) {
            if (tokens[index].text == "task" || tokens[index].text == "function")
                ++subprogramDepth;
            else if ((tokens[index].text == "endtask" ||
                      tokens[index].text == "endfunction") && subprogramDepth != 0)
                --subprogramDepth;
            if (tokens[index].text == "initial" &&
                subprogramDepth == 0)
                hasLogic = true;
        }
        auto segment = module + 2;
        int round = 0;
        unsigned assignmentSubprogramDepth = 0;
        for (auto index = module + 2; index < moduleEnd && !hasLogic; ++index) {
            if (tokens[index].text == "task" || tokens[index].text == "function")
                ++assignmentSubprogramDepth;
            else if ((tokens[index].text == "endtask" ||
                      tokens[index].text == "endfunction") &&
                     assignmentSubprogramDepth != 0)
                --assignmentSubprogramDepth;
            if (tokens[index].text == "(") ++round;
            else if (tokens[index].text == ")") --round;
            if (tokens[index].text != ";" || round != 0) continue;
            if (assignmentSubprogramDepth != 0 || nativeLines.continuous[index]) {
                segment = index + 1;
                continue;
            }
            bool declaration = false;
            bool assignment = false;
            int localRound = 0, square = 0, brace = 0;
            for (auto cursor = segment; cursor < index; ++cursor) {
                const auto& text = tokens[cursor].text;
                if (text == "(") ++localRound;
                else if (text == ")") --localRound;
                else if (text == "[") ++square;
                else if (text == "]") --square;
                else if (text == "{") ++brace;
                else if (text == "}") --brace;
                if (localRound == 0 && square == 0 && brace == 0 &&
                    declarationWords.contains(text)) declaration = true;
                if (localRound == 0 && square == 0 && brace == 0 &&
                    (text == "=" || text == "<=")) assignment = true;
            }
            if (!declaration && assignment) hasLogic = true;
            segment = index + 1;
        }
        if (hasLogic)
            emit(result, "GJB10157.5.3.4", source,
                 unit.location.line, 1,
                 "除顶层模块外，上层模块建议仅包含子模块的例化.");
    }
}

std::optional<std::size_t> simpleAssignmentTarget(
    const std::vector<parser::HdlToken>& tokens, std::size_t begin, std::size_t op) {
    if (begin >= op) return std::nullopt;
    auto cursor = op;
    while (cursor > begin && tokens[cursor - 1].text == "]") {
        --cursor;
        int depth = 1;
        while (cursor > begin && depth > 0) {
            --cursor;
            if (tokens[cursor].text == "]") ++depth;
            else if (tokens[cursor].text == "[") --depth;
        }
        if (depth != 0) return std::nullopt;
    }
    if (cursor == begin || tokens[cursor - 1].kind != parser::HdlTokenKind::Identifier)
        return std::nullopt;
    return cursor - 1;
}

void checkRegisteredVerilogModuleOutputs(AnalysisResult& result,
                                         const core::SourceFile& source,
                                         const std::vector<parser::HdlToken>& tokens) {
    for (const auto& unit : result.structure) {
        if (unit.kind != parser::DesignUnitKind::VerilogModule ||
            unit.location.file.lexically_normal() != source.path().lexically_normal()) continue;
        std::set<std::string> outputNames;
        for (const auto& port : unit.ports)
            if (port.direction == parser::PortDirection::Output) outputNames.insert(port.name);
        if (outputNames.empty()) continue;

        std::size_t module = tokens.size();
        for (std::size_t i = 0; i + 1 < tokens.size(); ++i) {
            if (tokens[i].text == "module" && tokens[i + 1].text == unit.name &&
                tokens[i + 1].line == unit.location.line) {
                module = i;
                break;
            }
        }
        if (module == tokens.size()) continue;
        auto moduleEnd = module + 2;
        while (moduleEnd < tokens.size() && tokens[moduleEnd].text != "endmodule") ++moduleEnd;

        const auto decimal = [](std::string_view text) -> std::optional<int> {
            int value = 0;
            const auto [last, error] = std::from_chars(
                text.data(), text.data() + text.size(), value);
            if (error != std::errc{} || last != text.data() + text.size() || value < 0)
                return std::nullopt;
            return value;
        };

        std::map<std::string, std::pair<int, int>> outputBounds;
        for (const auto& name : outputNames) outputBounds.emplace(name, std::pair{0, 0});
        const std::set<std::string_view> directionWords{"input", "output", "inout"};
        for (auto index = module + 2; index < moduleEnd; ++index) {
            if (tokens[index].text != "output") continue;
            auto limit = index + 1;
            while (limit < moduleEnd && tokens[limit].text != ";" &&
                   tokens[limit].text != ")" &&
                   !directionWords.contains(tokens[limit].text)) ++limit;
            std::pair<int, int> bounds{0, 0};
            for (auto cursor = index + 1; cursor + 4 < limit; ++cursor) {
                if (tokens[cursor].text != "[" || tokens[cursor + 2].text != ":" ||
                    tokens[cursor + 4].text != "]") continue;
                const auto left = decimal(tokens[cursor + 1].text);
                const auto right = decimal(tokens[cursor + 3].text);
                if (left && right) bounds = {*left, *right};
                break;
            }
            for (auto cursor = index + 1; cursor < limit; ++cursor)
                if (outputNames.contains(tokens[cursor].text))
                    outputBounds[tokens[cursor].text] = bounds;
        }

        std::set<std::string> registers;
        for (auto index = module + 2; index < moduleEnd; ++index) {
            if (tokens[index].text != "reg" && tokens[index].text != "logic") continue;
            int round = 0, square = 0, brace = 0;
            bool initializer = false;
            for (auto cursor = index + 1; cursor < moduleEnd; ++cursor) {
                const auto& text = tokens[cursor].text;
                if (text == "(") ++round;
                else if (text == ")") {
                    if (round == 0) break;
                    --round;
                } else if (text == "[") ++square;
                else if (text == "]") --square;
                else if (text == "{") ++brace;
                else if (text == "}") --brace;
                if (round == 0 && square == 0 && brace == 0) {
                    if (text == ";" || directionWords.contains(text)) break;
                    if (text == ",") { initializer = false; continue; }
                    if (text == "=") { initializer = true; continue; }
                }
                if (!initializer && square == 0 &&
                    tokens[cursor].kind == parser::HdlTokenKind::Identifier &&
                    text != "signed" && text != "unsigned" && text != "wire")
                    registers.insert(text);
            }
        }

        const std::set<std::string_view> rhsKeywords{
            "begin", "end", "if", "else", "case", "casez", "casex", "endcase",
            "for", "while", "repeat", "forever", "posedge", "negedge", "or",
            "assign", "always", "always_comb", "always_latch"
        };
        const auto hasNonRegisterRhs = [&](std::size_t begin, std::size_t end) {
            for (auto cursor = begin; cursor < end; ++cursor) {
                if (tokens[cursor].kind != parser::HdlTokenKind::Identifier ||
                    rhsKeywords.contains(tokens[cursor].text)) continue;
                if (!registers.contains(tokens[cursor].text)) return true;
            }
            return false;
        };

        std::map<std::pair<std::string, std::size_t>, std::set<int>> candidates;
        const auto record = [&](std::size_t begin, std::size_t op, std::size_t rhsEnd) {
            const auto target = simpleAssignmentTarget(tokens, begin, op);
            if (!target || !outputNames.contains(tokens[*target].text) ||
                !hasNonRegisterRhs(op + 1, rhsEnd)) return;
            const auto& name = tokens[*target].text;
            const auto [left, right] = outputBounds[name];
            auto& bits = candidates[{name, tokens[op].line}];
            if (*target + 1 < op && tokens[*target + 1].text == "[") {
                if (*target + 3 < op && tokens[*target + 3].text == "]") {
                    if (const auto bit = decimal(tokens[*target + 2].text))
                        if (*bit >= std::min(left, right) && *bit <= std::max(left, right))
                            bits.insert(*bit);
                    return;
                }
                if (*target + 5 < op && tokens[*target + 3].text == ":" &&
                    tokens[*target + 5].text == "]") {
                    const auto high = decimal(tokens[*target + 2].text);
                    const auto low = decimal(tokens[*target + 4].text);
                    if (!high || !low) return;
                    for (auto bit = std::min(*high, *low); bit <= std::max(*high, *low); ++bit)
                        if (bit >= std::min(left, right) && bit <= std::max(left, right))
                            bits.insert(bit);
                    return;
                }
                return;
            }
            for (auto bit = std::min(left, right); bit <= std::max(left, right); ++bit)
                bits.insert(bit);
        };

        for (auto index = module + 2; index < moduleEnd; ++index) {
            if (tokens[index].text == "assign") {
                auto end = index + 1;
                int round = 0, square = 0, brace = 0;
                for (; end < moduleEnd; ++end) {
                    const auto& text = tokens[end].text;
                    if (text == "(") ++round;
                    else if (text == ")") --round;
                    else if (text == "[") ++square;
                    else if (text == "]") --square;
                    else if (text == "{") ++brace;
                    else if (text == "}") --brace;
                    if (round == 0 && square == 0 && brace == 0 && text == ";") break;
                }
                auto segment = index + 1;
                round = square = brace = 0;
                for (auto cursor = index + 1; cursor <= end; ++cursor) {
                    const auto text = cursor < end ? tokens[cursor].text : ";";
                    if (text == "(") ++round;
                    else if (text == ")") --round;
                    else if (text == "[") ++square;
                    else if (text == "]") --square;
                    else if (text == "{") ++brace;
                    else if (text == "}") --brace;
                    if (round != 0 || square != 0 || brace != 0 ||
                        (text != "," && text != ";")) continue;
                    auto equal = cursor;
                    int localRound = 0, localSquare = 0, localBrace = 0;
                    for (auto item = segment; item < cursor; ++item) {
                        const auto& itemText = tokens[item].text;
                        if (itemText == "(") ++localRound;
                        else if (itemText == ")") --localRound;
                        else if (itemText == "[") ++localSquare;
                        else if (itemText == "]") --localSquare;
                        else if (itemText == "{") ++localBrace;
                        else if (itemText == "}") --localBrace;
                        else if (localRound == 0 && localSquare == 0 && localBrace == 0 &&
                                 itemText == "=") { equal = item; break; }
                    }
                    if (equal != cursor) record(segment, equal, cursor);
                    segment = cursor + 1;
                }
                index = end == moduleEnd ? index : end;
                continue;
            }

            const auto& word = tokens[index].text;
            if (word != "always" && word != "always_comb" && word != "always_latch") continue;
            auto body = index + 1;
            bool sequential = false;
            if (word == "always") {
                if (body >= moduleEnd || tokens[body].text != "@") continue;
                ++body;
                if (body < moduleEnd && tokens[body].text == "*") {
                    ++body;
                } else if (body < moduleEnd && tokens[body].text == "(") {
                    const auto close = closeParen(tokens, body);
                    if (close >= moduleEnd) continue;
                    for (auto event = body + 1; event < close; ++event)
                        sequential |= tokens[event].text == "posedge" || tokens[event].text == "negedge";
                    body = close + 1;
                } else continue;
            }
            const auto end = statementEnd(tokens, body);
            if (end > moduleEnd) continue;
            if (!sequential) {
                auto segment = body;
                for (auto cursor = body; cursor <= end; ++cursor) {
                    if (cursor < end && tokens[cursor].text != ";") continue;
                    auto op = cursor;
                    int round = 0, square = 0, brace = 0;
                    for (auto item = segment; item < cursor; ++item) {
                        const auto& text = tokens[item].text;
                        if (text == "(") ++round;
                        else if (text == ")") --round;
                        else if (text == "[") ++square;
                        else if (text == "]") --square;
                        else if (text == "{") ++brace;
                        else if (text == "}") --brace;
                        else if (round == 0 && square == 0 && brace == 0 &&
                                 (text == "=" || text == "<=")) { op = item; break; }
                    }
                    if (op != cursor) record(segment, op, cursor);
                    segment = cursor + 1;
                }
            }
            index = end == 0 ? index : end - 1;
        }

        for (const auto& [key, bits] : candidates) {
            if (bits.empty()) continue;
            const auto& [name, line] = key;
            const auto [left, right] = outputBounds[name];
            const auto declaredLow = std::min(left, right);
            const auto declaredHigh = std::max(left, right);
            const bool fullWidth = bits.size() == static_cast<std::size_t>(declaredHigh - declaredLow + 1) &&
                                   *bits.begin() == declaredLow && *bits.rbegin() == declaredHigh;
            if (fullWidth) {
                emit(result, "GJB10157.5.3.5", source, line, 1,
                     "未寄存的模块输出端口" + name);
                continue;
            }
            auto first = bits.begin();
            while (first != bits.end()) {
                auto last = first;
                auto next = std::next(last);
                while (next != bits.end() && *next == *last + 1) {
                    last = next;
                    ++next;
                }
                auto message = "未寄存的模块输出端口" + name + "[";
                if (first == last) message += std::to_string(*first);
                else message += std::to_string(*last) + ":" + std::to_string(*first);
                message += "]";
                emit(result, "GJB10157.5.3.5", source, line, 1, std::move(message));
                first = next;
            }
        }
    }
}

void checkRegisterOutputUsedAsClock(AnalysisResult& result,
                                    const core::SourceFile& source) {
    for (const auto& unit : result.structure) {
        if (unit.kind != parser::DesignUnitKind::VerilogModule ||
            unit.location.file.lexically_normal() != source.path().lexically_normal()) continue;
        std::map<std::string, const parser::SequentialProcessInfo*> registerWriters;
        for (const auto& process : unit.sequentialProcesses)
            for (const auto& signal : process.writes)
                registerWriters.try_emplace(signal, &process);
        std::set<std::string> reported;
        for (const auto& consumer : unit.sequentialProcesses) {
            const auto writer = registerWriters.find(consumer.clock);
            if (writer == registerWriters.end() ||
                !reported.insert(consumer.clock).second) continue;
            emit(result, "GJB10157.6.1.1", source,
                 writer->second->location.line, 1,
                 "禁止将寄存器的输出" + consumer.clock +
                 "直接连接到其他寄存器的时钟管脚");
        }
    }
}

void checkSequentiallyGeneratedAsyncReset(AnalysisResult& result,
                                          const core::SourceFile& source,
                                          const std::vector<parser::HdlToken>& tokens) {
    for (std::size_t module = 0; module + 1 < tokens.size(); ++module) {
        if (tokens[module].text != "module" ||
            tokens[module + 1].kind != parser::HdlTokenKind::Identifier) continue;
        auto moduleEnd = module + 2;
        while (moduleEnd < tokens.size() && tokens[moduleEnd].text != "endmodule")
            ++moduleEnd;
        const auto unit = std::ranges::find_if(result.structure, [&](const auto& candidate) {
            return candidate.kind == parser::DesignUnitKind::VerilogModule &&
                   candidate.location.file.lexically_normal() == source.path().lexically_normal() &&
                   candidate.name == tokens[module + 1].text &&
                   candidate.location.line == tokens[module + 1].line;
        });
        if (unit == result.structure.end()) {
            module = moduleEnd;
            continue;
        }
        std::set<std::string> asynchronousResets;
        for (const auto& reset : unit->resets)
            if (reset.asynchronousObserved) asynchronousResets.insert(reset.signal);
        if (asynchronousResets.empty()) {
            module = moduleEnd;
            continue;
        }

        for (auto process = module + 2; process + 3 < moduleEnd; ++process) {
            if ((tokens[process].text != "always" && tokens[process].text != "always_ff") ||
                tokens[process + 1].text != "@" || tokens[process + 2].text != "(") continue;
            const auto sensitivityEnd = closeParen(tokens, process + 2);
            if (sensitivityEnd >= moduleEnd || sensitivityEnd + 1 >= moduleEnd) continue;
            const bool edgeTriggered = std::ranges::any_of(
                tokens.begin() + static_cast<std::ptrdiff_t>(process + 3),
                tokens.begin() + static_cast<std::ptrdiff_t>(sensitivityEnd),
                [](const auto& token) {
                    return token.text == "posedge" || token.text == "negedge";
                });
            if (!edgeTriggered) continue;
            const auto bodyBegin = sensitivityEnd + 1;
            const auto bodyEnd = statementEnd(tokens, bodyBegin);
            if (bodyEnd <= bodyBegin || bodyEnd > moduleEnd) continue;
            auto segment = bodyBegin;
            int parentheses = 0;
            for (auto at = bodyBegin; at < bodyEnd; ++at) {
                if (tokens[at].text == "(") ++parentheses;
                else if (tokens[at].text == ")" && parentheses > 0) --parentheses;
                if (tokens[at].text == ";") {
                    segment = at + 1;
                    continue;
                }
                if (parentheses != 0 ||
                    (tokens[at].text != "=" && tokens[at].text != "<=")) continue;
                // Native target normalization for selected/compound lvalues has
                // not been recovered; keep those paths review-required.
                if (at > segment && tokens[at - 1].text == "]") continue;
                const auto target = simpleAssignmentTarget(tokens, segment, at);
                if (!target || !asynchronousResets.contains(tokens[*target].text)) continue;
                const auto& written = tokens[*target];
                emit(result, "GJB10157.6.2.8", source,
                     written.line, 1,
                     "异步复位" + written.text + "由时序逻辑驱动", written.text);
            }
            process = bodyEnd > process ? bodyEnd - 1 : process;
        }
        module = moduleEnd;
    }
}

void checkResetConditionEdgePolarity(
    AnalysisResult& result, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens) {
    const auto constantValue = [](const parser::HdlToken& token)
        -> std::optional<std::uint32_t> {
        if (token.kind != parser::HdlTokenKind::Number) return std::nullopt;
        auto text = token.text;
        text.erase(std::remove(text.begin(), text.end(), '_'), text.end());
        if (text == "'0") return 0;
        if (text == "'1") return 1;
        if (text == "'x" || text == "'X" || text == "'z" || text == "'Z") return 0;
        const auto quote = text.find('\'');
        std::uint32_t width = 0;
        bool signedValue = false;
        unsigned base = 10;
        std::size_t digits = 0;
        if (quote != std::string::npos) {
            for (std::size_t at = 0; at < quote; ++at) {
                if (text[at] < '0' || text[at] > '9' ||
                    width > (0x7fffffffU - (text[at] - '0')) / 10U)
                    return std::nullopt;
                width = width * 10U + static_cast<unsigned>(text[at] - '0');
            }
            if (quote != 0 && width == 0) return std::nullopt;
            digits = quote + 1;
            if (digits < text.size() && text[digits] == 's') {
                signedValue = true;
                ++digits;
            }
            if (digits >= text.size()) return std::nullopt;
            switch (text[digits++]) {
            case 'b': case 'B': base = 2; break;
            case 'o': case 'O': base = 8; break;
            case 'd': case 'D': base = 10; break;
            case 'h': case 'H': base = 16; break;
            default: return std::nullopt;
            }
        }
        if (digits == text.size()) return std::nullopt;
        const auto valueBegin = digits;
        std::uint32_t value = 0;
        for (; digits < text.size(); ++digits) {
            const auto digit = text[digits];
            unsigned number;
            if (quote != std::string::npos &&
                (digit == 'x' || digit == 'X' || digit == 'z' || digit == 'Z' || digit == '?')) {
                // Decimal permits a single unknown marker; mixed decimal
                // digits/markers take the native invalid-literal path.
                if (base == 10) {
                    if (text.size() == valueBegin + 1) return 0;
                    return std::nullopt;
                }
                number = 0;
            } else if (digit >= '0' && digit <= '9') number = digit - '0';
            else if (digit >= 'a' && digit <= 'f') number = digit - 'a' + 10;
            else if (digit >= 'A' && digit <= 'F') number = digit - 'A' + 10;
            else return std::nullopt;
            if (number >= base) return std::nullopt;
            value = value * base + number;
        }
        if (width != 0 && width < 32) {
            const auto mask = (std::uint32_t{1} << width) - 1U;
            value &= mask;
            if (signedValue && (value & (std::uint32_t{1} << (width - 1U))))
                value |= ~mask;
        }
        return value;
    };

    // Primary -> mintypmax -> expression transfers the existing AST pointer.
    // One child is preserved; three children select the typical (middle) one.
    const auto primaryRange = [&](std::size_t begin, std::size_t end) {
        while (begin < end && tokens[begin].text == "(" &&
               closeParen(tokens, begin) + 1 == end) {
            ++begin;
            --end;
            int depth = 0;
            int conditional = 0;
            std::vector<std::size_t> separators;
            for (auto at = begin; at < end; ++at) {
                const auto& word = tokens[at].text;
                if (word == "(" || word == "[" || word == "{") ++depth;
                else if (word == ")" || word == "]" || word == "}") --depth;
                else if (depth == 0 && word == "?") ++conditional;
                else if (depth == 0 && word == ":") {
                    if (conditional > 0) --conditional;
                    else separators.push_back(at);
                }
            }
            if (conditional != 0 || (!separators.empty() && separators.size() != 2))
                return std::pair{end, end};
            if (separators.size() == 2) {
                begin = separators[0] + 1;
                end = separators[1];
            }
        }
        return std::pair{begin, end};
    };
    const auto identifierRange = [&](std::size_t begin, std::size_t end) {
        if (begin == end || tokens[begin].kind != parser::HdlTokenKind::Identifier) return false;
        auto at = begin + 1;
        while (at < end && tokens[at].text == "[") {
            const auto opening = at++;
            int depth = 1;
            for (; at < end && depth != 0; ++at) {
                if (tokens[at].text == "[") ++depth;
                else if (tokens[at].text == "]") --depth;
            }
            if (depth != 0 || at == opening + 2) return false;
        }
        return at == end;
    };
    const auto comparisonRoot = [&](std::size_t begin, std::size_t end)
        -> std::optional<std::size_t> {
        std::optional<std::size_t> comparison;
        int depth = 0;
        bool operand = true;
        for (auto at = begin; at < end; ++at) {
            const auto& word = tokens[at].text;
            if (word == "(" || word == "[" || word == "{") ++depth;
            else if (word == ")" || word == "]" || word == "}") {
                if (--depth < 0) return std::nullopt;
                if (depth == 0) operand = false;
            } else if (depth == 0) {
                if (operand) {
                    if (word == "+" || word == "-" || word == "!" || word == "~" ||
                        word == "&" || word == "|" || word == "^" || word == "~&" ||
                        word == "~|" || word == "~^" || word == "^~") continue;
                    operand = false;
                } else {
                    // These binary operators bind below equality. Their AST
                    // roots cannot enter the native equality report branch.
                    if (word == "?" || word == ":" || word == "||" || word == "&&" ||
                        word == "|" || word == "^" || word == "~^" || word == "^~" || word == "&")
                        return std::nullopt;
                    if (word == "==" || word == "!=" || word == "===" || word == "!==")
                        comparison = at; // Equal precedence is left-associative.
                    operand = true;
                }
            }
        }
        return depth == 0 && !operand ? comparison : std::nullopt;
    };
    const auto statementRange = [&](std::size_t begin, std::size_t end) {
        while (begin < end && tokens[begin].text == "begin" &&
               tokens[end - 1].text == "end" && statementEnd(tokens, begin) == end) {
            ++begin;
            --end;
            if (begin + 1 < end && tokens[begin].text == ":") begin += 2;
        }
        return std::pair{begin, end};
    };
    using ResetValueRange = std::pair<std::size_t, std::size_t>;
    struct ResetAssignment {
        std::size_t target;
        ResetValueRange value;
    };
    const auto simpleAssignment = [&](std::size_t begin, std::size_t end)
        -> std::optional<ResetAssignment> {
        const auto [first, last] = statementRange(begin, end);
        if (last < first + 4 || tokens[first].kind != parser::HdlTokenKind::Identifier ||
            (tokens[first + 1].text != "=" && tokens[first + 1].text != "<=") ||
            tokens[last - 1].text != ";") return std::nullopt;
        const auto [rhs, rhsEnd] = primaryRange(first + 2, last - 1);
        if (rhs >= rhsEnd) return std::nullopt;
        return ResetAssignment{first, {rhs, rhsEnd}};
    };
    using ResetAssignments = std::map<std::string, ResetValueRange>;
    std::function<std::optional<ResetAssignments>(std::size_t, std::size_t)> branchAssignments;
    branchAssignments = [&](std::size_t begin, std::size_t end)
        -> std::optional<ResetAssignments> {
        const auto [first, last] = statementRange(begin, end);
        ResetAssignments assignments;
        for (auto at = first; at < last;) {
            if (tokens[at].text == ";") { ++at; continue; }
            const auto memberEnd = statementEnd(tokens, at);
            if (memberEnd <= at || memberEnd > last) return std::nullopt;
            if (tokens[at].text == "begin") {
                const auto nested = branchAssignments(at, memberEnd);
                if (!nested) return std::nullopt;
                for (const auto& [name, rhs] : *nested)
                    if (!assignments.emplace(name, rhs).second) return std::nullopt;
            } else {
                const auto assignment = simpleAssignment(at, memberEnd);
                if (!assignment ||
                    !assignments.emplace(tokens[assignment->target].text, assignment->value).second)
                    return std::nullopt;
            }
            at = memberEnd;
        }
        if (assignments.empty()) return std::nullopt;
        return assignments;
    };
    const VerilogConstantExpressions symbols(tokens);
    detail::NativeVerilogInteger integerFold(tokens, symbols);
    std::vector<ResetValueRange> activeInitializers;
    std::function<bool(std::size_t, std::size_t, unsigned)> constantResetValue;
    constantResetValue = [&](std::size_t begin, std::size_t end, unsigned depth) {
        if (depth >= 256) return false;
        const auto [first, last] = primaryRange(begin, end);
        if (first >= last) return false;
        // A recovered immutable value also proves constant reset data, including
        // supported concatenations; overridable bindings retain grammar checks.
        if (integerFold.evaluate(first, last)) return true;
        bool operand = true;
        for (auto at = first; at < last;) {
            const auto& word = tokens[at].text;
            if (operand) {
                if (word == "+" || word == "-" || word == "!" || word == "~" ||
                    word == "&" || word == "|" || word == "^" || word == "~&" ||
                    word == "~|" || word == "~^" || word == "^~") { ++at; continue; }
                if (word == "(") {
                    const auto close = closeParen(tokens, at);
                    if (close >= last || !constantResetValue(at, close + 1, depth + 1))
                        return false;
                    at = close + 1;
                } else {
                    if (!constantValue(tokens[at])) {
                        const auto initializer = symbols.parameterInitializer(at);
                        if (!initializer ||
                            std::ranges::find(activeInitializers, *initializer) != activeInitializers.end())
                            return false;
                        activeInitializers.push_back(*initializer);
                        const bool known = constantResetValue(
                            initializer->first, initializer->second, depth + 1);
                        activeInitializers.pop_back();
                        if (!known) return false;
                    }
                    ++at;
                }
                operand = false;
            } else {
                if (word != "+" && word != "-" && word != "*" && word != "/" &&
                    word != "%" && word != "**" && word != "<<" && word != ">>" &&
                    word != "<<<" && word != ">>>" && word != "<" && word != ">" &&
                    word != "<=" && word != ">=" && word != "==" && word != "!=" &&
                    word != "===" && word != "!==" && word != "&&" && word != "||" &&
                    word != "&" && word != "|" && word != "^" && word != "~^" && word != "^~")
                    return false;
                operand = true;
                ++at;
            }
        }
        return !operand;
    };

    // runRulesPrepare snapshots modules after proc_arst. The native rule
    // accepts only level-sensitive reset syncs (type < 2); proc_arst keeps a
    // sole edge sync in its edge-trigger branch. A complete leaf module with
    // no multi-edge process cannot establish that reset catalog in this path.
    // This is a necessary gate, not recovery of the full synthesized catalog.
    std::vector<bool> resetCatalogPossible(tokens.size(), true);
    std::vector<std::size_t> resetCatalogOwner(tokens.size(), tokens.size());
    // Publish names only when every multi-edge process is recovered below.
    // Otherwise absence from a partial set cannot exclude a native candidate.
    std::map<std::size_t, std::set<std::string>> resetNameCatalogs;
    std::map<std::size_t, std::set<std::string>> nonScalarEventNames;
    for (std::size_t module = 0; module < tokens.size(); ++module) {
        if (tokens[module].text != "module") continue;
        auto end = module + 1;
        while (end < tokens.size() && tokens[end].text != "endmodule") ++end;
        if (end == tokens.size()) continue;
        auto name = module + 1;
        if (tokens[name].text == "automatic" || tokens[name].text == "static") ++name;
        bool knownLeaf = false;
        const parser::DesignUnitInfo* moduleInfo = nullptr;
        if (name < end) {
            for (const auto& unit : result.structure) {
                if (unit.kind == parser::DesignUnitKind::VerilogModule &&
                    unit.name == tokens[name].text &&
                    unit.location.file.lexically_normal() == source.path().lexically_normal() &&
                    unit.location.line >= tokens[module].line && unit.location.line <= tokens[end].line) {
                    knownLeaf = unit.instances.empty();
                    moduleInfo = &unit;
                    break;
                }
            }
        }
        const auto signalWidths = moduleInfo ? nativeResetSignalWidths(*moduleInfo, source, tokens)
                                            : std::map<std::string, std::size_t>{};
        const auto scalar = [&](const std::string& signal) {
            const auto found = signalWidths.find(signal);
            return found != signalWidths.end() && found->second == 1;
        };
        const auto oneBitConstantPort = [&](std::size_t begin, std::size_t finish) {
            const auto [first, last] = primaryRange(begin, finish);
            if (last != first + 1 || !constantValue(tokens[first])) return false;
            auto text = tokens[first].text;
            text.erase(std::remove(text.begin(), text.end(), '_'), text.end());
            const auto quote = text.find('\'');
            if (quote == std::string::npos || quote == 0) return false;
            unsigned width = 0;
            for (std::size_t at = 0; at < quote; ++at) {
                if (text[at] < '0' || text[at] > '9') return false;
                width = width * 10U + static_cast<unsigned>(text[at] - '0');
                if (width > 1) return false;
            }
            return width == 1;
        };
        // Native root matching includes $eq/$eqx/$ne/$nex with a constant
        // port and a recursively matched one-bit port. This recovers the
        // unique scalar origin only; it does not extend diagnostic IF shapes.
        std::function<std::optional<std::size_t>(std::size_t, std::size_t, bool)> resetRoot;
        resetRoot = [&](std::size_t begin, std::size_t finish, bool oneBitContext)
            -> std::optional<std::size_t> {
            const auto [first, last] = primaryRange(begin, finish);
            if (first >= last) return std::nullopt;
            if (last == first + 1 &&
                tokens[first].kind == parser::HdlTokenKind::Identifier &&
                scalar(tokens[first].text) && symbols.isDeclaredRuntimeIdentifier(first))
                return first;
            // Identifier generation preserves its wire width. Operator Y
            // widths can instead grow with a wider comparison operand hint.
            if (!oneBitContext) return std::nullopt;
            const auto comparison = comparisonRoot(first, last);
            if (comparison) {
                const auto [left, leftEnd] = primaryRange(first, *comparison);
                const auto [right, rightEnd] = primaryRange(*comparison + 1, last);
                if (constantResetValue(left, leftEnd, 0))
                    return resetRoot(right, rightEnd, oneBitConstantPort(left, leftEnd));
                if (constantResetValue(right, rightEnd, 0))
                    return resetRoot(left, leftEnd, oneBitConstantPort(right, rightEnd));
                return std::nullopt;
            }
            if (tokens[first].text == "!" || tokens[first].text == "~")
                return resetRoot(first + 1, last, true);
            return std::nullopt;
        };
        bool catalogClosed = knownLeaf;
        std::set<std::string> resetNames;
        // Alias-producing declarations and elaboration can change the netlist
        // names. Do not publish a closed catalog for those unresolved forms.
        for (auto at = module + 1; at < end; ++at) {
            const auto& word = tokens[at].text;
            if (word == "assign" || word == "generate" || word == "genvar" ||
                word == "function" || word == "task" || word == "alias" || word == "bind" ||
                word == "integer" || word == "int" || word == "shortint" || word == "longint" ||
                word == "byte" || word == "time" || word == "real" || word == "shortreal" ||
                word == "realtime" || word == "struct" || word == "union" || word == "typedef" ||
                word == "enum" || word == "type")
                catalogClosed = false;
            if (word == "wire" || word == "reg" || word == "logic" || word == "bit") {
                for (auto declaration = at + 1; declaration < end &&
                     tokens[declaration].text != ";"; ++declaration) {
                    if (tokens[declaration].text == "=") catalogClosed = false;
                }
            }
        }
        // Level-reset roots are one bit. Formatting a slice of a wider wire
        // includes its range, while this rule looks up the AST base name.
        // Keep this necessary name filter separate from catalog completeness.
        if (catalogClosed) {
            for (const auto& [signal, width] : signalWidths)
                if (width > 1) nonScalarEventNames[module].insert(signal);
        }
        bool multiEdge = false;
        for (auto process = module + 1; process + 3 < end; ++process) {
            if ((tokens[process].text != "always" && tokens[process].text != "always_ff") ||
                tokens[process + 1].text != "@" || tokens[process + 2].text != "(") continue;
            const auto eventEnd = closeParen(tokens, process + 2);
            if (eventEnd >= end) continue;
            std::size_t edges = 0;
            for (auto at = process + 3; at < eventEnd; ++at) {
                if (tokens[at].text == "posedge" || tokens[at].text == "negedge") ++edges;
            }
            if (edges > 1) {
                multiEdge = true;
                if (tokens[process].text != "always") catalogClosed = false;
                std::set<std::string> events;
                for (auto at = process + 3; at < eventEnd; ++at) {
                    if (tokens[at].text != "posedge" && tokens[at].text != "negedge") continue;
                    auto eventLast = at + 1;
                    int depth = 0;
                    for (; eventLast < eventEnd; ++eventLast) {
                        const auto& word = tokens[eventLast].text;
                        if (depth == 0 && (word == "or" || word == ",")) break;
                        if (word == "(" || word == "[" || word == "{") ++depth;
                        else if (word == ")" || word == "]" || word == "}") --depth;
                    }
                    const auto [first, last] = primaryRange(at + 1, eventLast);
                    if (last == first + 1 && tokens[first].kind == parser::HdlTokenKind::Identifier &&
                        scalar(tokens[first].text)) events.insert(tokens[first].text);
                    at = eventLast;
                }
                const auto bodyEnd = statementEnd(tokens, eventEnd + 1);
                if (events.size() != edges || bodyEnd > end) { catalogClosed = false; continue; }
                const auto [root, rootEnd] = statementRange(eventEnd + 1, bodyEnd);
                if (root + 2 >= rootEnd || tokens[root].text != "if" ||
                    tokens[root + 1].text != "(" || statementEnd(tokens, root) != rootEnd) {
                    catalogClosed = false; continue;
                }
                const auto conditionEnd = closeParen(tokens, root + 1);
                const auto condition = resetRoot(root + 2, conditionEnd, true);
                const auto thenEnd = statementEnd(tokens, conditionEnd + 1);
                if (!condition || thenEnd >= rootEnd || tokens[thenEnd].text != "else") {
                    catalogClosed = false; continue;
                }
                const auto thenAssignments = branchAssignments(conditionEnd + 1, thenEnd);
                const auto elseAssignments = branchAssignments(thenEnd + 1, rootEnd);
                bool assignmentsKnown = thenAssignments && elseAssignments &&
                    thenAssignments->size() == elseAssignments->size();
                if (assignmentsKnown) {
                    for (const auto& [target, rhs] : *thenAssignments) {
                        const auto other = elseAssignments->find(target);
                        const auto targetWidth = signalWidths.find(target);
                        const auto runtimeData = [&](ResetValueRange value) {
                            const auto [at, last] = value;
                            if (last != at + 1) return false;
                            if (!symbols.isDeclaredRuntimeIdentifier(at)) return false;
                            const auto dataWidth = signalWidths.find(tokens[at].text);
                            return dataWidth != signalWidths.end() &&
                                targetWidth != signalWidths.end() &&
                                dataWidth->second == targetWidth->second;
                        };
                        if (targetWidth == signalWidths.end() || other == elseAssignments->end() ||
                            !((constantResetValue(rhs.first, rhs.second, 0) &&
                               runtimeData(other->second)) ||
                              (constantResetValue(other->second.first, other->second.second, 0) &&
                               runtimeData(rhs)))) {
                            assignmentsKnown = false;
                            break;
                        }
                    }
                }
                if (!assignmentsKnown) {
                    catalogClosed = false; continue;
                }
                if (events.contains(tokens[*condition].text)) resetNames.insert(tokens[*condition].text);
            }
            process = eventEnd;
        }
        for (auto at = module; at <= end; ++at) resetCatalogOwner[at] = module;
        if (catalogClosed) resetNameCatalogs.emplace(module, std::move(resetNames));
        if (knownLeaf && !multiEdge) {
            for (auto at = module; at <= end; ++at) resetCatalogPossible[at] = false;
        }
        module = end;
    }

    for (std::size_t index = 0; index + 3 < tokens.size(); ++index) {
        if (!resetCatalogPossible[index]) continue;
        if (tokens[index].text != "always" || tokens[index + 1].text != "@" ||
            tokens[index + 2].text != "(") continue;
        const auto sensitivityEnd = closeParen(tokens, index + 2);
        if (sensitivityEnd == tokens.size()) continue;

        std::map<std::string, bool> edgePolarity;
        for (auto at = index + 3; at + 1 < sensitivityEnd; ++at) {
            if (tokens[at].text != "posedge" && tokens[at].text != "negedge") continue;
            auto eventEnd = at + 1;
            int depth = 0;
            for (; eventEnd < sensitivityEnd; ++eventEnd) {
                const auto& word = tokens[eventEnd].text;
                if (depth == 0 && (word == "or" || word == ",")) break;
                if (word == "(" || word == "[" || word == "{") ++depth;
                else if (word == ")" || word == "]" || word == "}") --depth;
            }
            const auto [first, last] = primaryRange(at + 1, eventEnd);
            if (identifierRange(first, last) && !constantResetValue(first, last, 0))
                edgePolarity[tokens[first].text] = tokens[at].text == "posedge";
            at = eventEnd;
        }
        if (const auto wide = nonScalarEventNames.find(resetCatalogOwner[index]);
            wide != nonScalarEventNames.end()) {
            std::erase_if(edgePolarity, [&](const auto& event) {
                return wide->second.contains(event.first);
            });
        }
        if (const auto catalog = resetNameCatalogs.find(resetCatalogOwner[index]);
            catalog != resetNameCatalogs.end()) {
            std::erase_if(edgePolarity, [&](const auto& event) {
                return !catalog->second.contains(event.first);
            });
        }
        if (edgePolarity.empty() || sensitivityEnd + 1 >= tokens.size()) continue;
        const auto bodyEnd = statementEnd(tokens, sensitivityEnd + 1);
        if (bodyEnd <= sensitivityEnd + 1 || bodyEnd > tokens.size()) continue;

        for (auto at = sensitivityEnd + 1; at + 2 < bodyEnd; ++at) {
            if (tokens[at].text != "if" || tokens[at + 1].text != "(") continue;
            const auto conditionEnd = closeParen(tokens, at + 1);
            if (conditionEnd >= bodyEnd) continue;
            const auto [first, last] = primaryRange(at + 2, conditionEnd);
            if (first == last) continue;

            std::string signal;
            std::optional<std::uint32_t> conditionPolarity;
            auto diagnosticAt = first;
            if (identifierRange(first, last)) {
                signal = tokens[first].text;
                conditionPolarity = true;
            } else if (tokens[first].text == "!") {
                const auto [operand, operandEnd] = primaryRange(first + 1, last);
                if (identifierRange(operand, operandEnd)) {
                    signal = tokens[operand].text;
                    conditionPolarity = false;
                }
            } else {
                const auto equality = comparisonRoot(first, last);
                if (equality && tokens[*equality].text == "==") {
                    const auto [left, leftEnd] = primaryRange(first, *equality);
                    const auto [right, rightEnd] = primaryRange(*equality + 1, last);
                    const auto cacheExpression = [&](std::size_t begin, std::size_t end)
                        -> std::optional<std::pair<std::uint32_t, std::size_t>> {
                        if (end == begin + 1) {
                            if (const auto cached = constantValue(tokens[begin]))
                                return std::pair{*cached, begin};
                        }
                        if (const auto value = integerFold.evaluate(begin, end))
                            return std::pair{value->cache(), value->source};
                        return std::nullopt;
                    };
                    const auto compare = [&](std::size_t name, std::size_t nameEnd,
                                             std::size_t value, std::size_t valueEnd) {
                        if (!identifierRange(name, nameEnd)) return false;
                        const auto cached = cacheExpression(value, valueEnd);
                        if (!cached) return false;
                        signal = tokens[name].text;
                        conditionPolarity = cached->first;
                        diagnosticAt = cached->second;
                        return true;
                    };
                    if (!compare(left, leftEnd, right, rightEnd))
                        compare(right, rightEnd, left, leftEnd);
                }
            }
            const auto edge = edgePolarity.find(signal);
            if (!conditionPolarity || edge == edgePolarity.end() ||
                *conditionPolarity == edge->second) continue;
            // Native equality branches copy the constant child's +0x210;
            // direct/unary branches copy the condition node's +0x210.
            // The native report has no column field.
            emit(result, "GJB10157.7.1.3", source, tokens[diagnosticAt].line,
                 1,
                 "复位信号的触发条件与进入条件必须一致.");
            result.violations.back().severity = Severity::Warning;
        }
        index = bodyEnd == 0 ? index : bodyEnd - 1;
    }
}

void checkFlipFlopAsyncResetCoverage(
    AnalysisResult& result, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens) {
    const auto constantBit = [](const parser::HdlToken& token) -> std::optional<bool> {
        if (token.kind != parser::HdlTokenKind::Number) return std::nullopt;
        auto text = lower(token.text);
        text.erase(std::remove(text.begin(), text.end(), '_'), text.end());
        static const std::set<std::string> zeros{
            "0", "1'b0", "1'd0", "1'h0", "1'o0"
        };
        static const std::set<std::string> ones{
            "1", "1'b1", "1'd1", "1'h1", "1'o1"
        };
        if (zeros.contains(text)) return false;
        if (ones.contains(text)) return true;
        return std::nullopt;
    };
    const auto condition = [&](std::size_t open, std::size_t close)
        -> std::optional<std::pair<std::string, bool>> {
        auto first = open + 1;
        auto last = close;
        while (first < last && tokens[first].text == "(" &&
               closeParen(tokens, first) + 1 == last) {
            ++first;
            --last;
        }
        if (last == first + 1 &&
            tokens[first].kind == parser::HdlTokenKind::Identifier)
            return std::pair{tokens[first].text, true};
        if (last == first + 2 &&
            (tokens[first].text == "!" || tokens[first].text == "~") &&
            tokens[first + 1].kind == parser::HdlTokenKind::Identifier)
            return std::pair{tokens[first + 1].text, false};
        if (last == first + 3 && tokens[first + 1].text == "==") {
            if (tokens[first].kind == parser::HdlTokenKind::Identifier) {
                if (const auto bit = constantBit(tokens[first + 2]))
                    return std::pair{tokens[first].text, *bit};
            } else if (tokens[first + 2].kind == parser::HdlTokenKind::Identifier) {
                if (const auto bit = constantBit(tokens[first]))
                    return std::pair{tokens[first + 2].text, *bit};
            }
        }
        return std::nullopt;
    };
    const auto targets = [&](std::size_t begin, std::size_t end) {
        std::map<std::string, std::size_t> found;
        auto segment = begin;
        static const std::set<std::string> declarations{
            "reg", "wire", "logic", "bit", "byte", "shortint", "int",
            "longint", "integer", "time", "realtime"
        };
        for (auto at = begin; at < end; ++at) {
            if (tokens[at].text == ";") {
                segment = at + 1;
                continue;
            }
            if (tokens[at].text != "=" && tokens[at].text != "<=") continue;
            bool declaration = false;
            for (auto cursor = segment; cursor < at; ++cursor)
                declaration |= declarations.contains(tokens[cursor].text);
            if (declaration) continue;
            if (const auto target = simpleAssignmentTarget(tokens, segment, at))
                found.try_emplace(tokens[*target].text, *target);
        }
        return found;
    };

    // Precompute module boundaries and parameter/localparam names once per module (O(N) instead of O(P * N))!
    struct CachedModuleParams {
        std::size_t begin{0};
        std::size_t end{0};
        std::set<std::string> parameterNames;
    };
    std::vector<CachedModuleParams> moduleParams;
    for (std::size_t m = 0; m < tokens.size(); ++m) {
        if (tokens[m].text != "module") continue;
        std::size_t mEnd = m + 1;
        while (mEnd < tokens.size() && tokens[mEnd].text != "endmodule") ++mEnd;
        CachedModuleParams entry{m, mEnd, {}};
        for (auto declaration = m; declaration < mEnd; ++declaration) {
            if (tokens[declaration].text != "parameter" &&
                tokens[declaration].text != "localparam") continue;
            auto segment = declaration + 1;
            int depth = 0;
            for (auto cursor = segment; cursor < mEnd; ++cursor) {
                const auto& text = tokens[cursor].text;
                if (depth == 0 && text == "=") {
                    if (cursor > segment &&
                        tokens[cursor - 1].kind == parser::HdlTokenKind::Identifier)
                        entry.parameterNames.insert(tokens[cursor - 1].text);
                }
                if (depth == 0 && (text == ";" || text == ")")) break;
                if (depth == 0 && text == ",") segment = cursor + 1;
                if (text == "(" || text == "[" || text == "{") ++depth;
                else if (text == ")" || text == "]" || text == "}") --depth;
            }
        }
        moduleParams.push_back(std::move(entry));
        m = mEnd;
    }
    static const std::set<std::string> emptyParameterNames;
    const auto paramsForToken = [&](std::size_t pos) -> const std::set<std::string>& {
        auto it = std::upper_bound(moduleParams.begin(), moduleParams.end(), pos,
            [](std::size_t p, const CachedModuleParams& entry) { return p < entry.begin; });
        if (it != moduleParams.begin()) {
            --it;
            if (pos >= it->begin && pos <= it->end) return it->parameterNames;
        }
        return emptyParameterNames;
    };

    for (std::size_t index = 0; index + 3 < tokens.size(); ++index) {
        if (tokens[index].text != "always" || tokens[index + 1].text != "@" ||
            tokens[index + 2].text != "(") continue;
        const auto sensitivityEnd = closeParen(tokens, index + 2);
        if (sensitivityEnd == tokens.size() || sensitivityEnd + 1 >= tokens.size()) continue;
        std::map<std::string, bool> edges;
        for (auto at = index + 3; at + 1 < sensitivityEnd; ++at) {
            if ((tokens[at].text != "posedge" && tokens[at].text != "negedge") ||
                tokens[at + 1].kind != parser::HdlTokenKind::Identifier) continue;
            edges[tokens[at + 1].text] = tokens[at].text == "posedge";
        }
        if (edges.empty()) continue;
        const auto bodyStart = sensitivityEnd + 1;
        const auto bodyEnd = statementEnd(tokens, bodyStart);
        if (bodyEnd <= bodyStart || bodyEnd > tokens.size()) continue;

        const auto& parameterNames = paramsForToken(index);
        const auto checkNativeCoverage = [&](std::size_t bodyStart, std::size_t bodyEnd,
                                              bool singleEdge) {
            auto processTargets = targets(bodyStart, bodyEnd);
            std::map<std::string, bool> coverage;
            int conditionDepth = 0;
            for (auto op = bodyStart; op + 2 < bodyEnd; ++op) {
                if (tokens[op].text == "(") ++conditionDepth;
                else if (tokens[op].text == ")") --conditionDepth;
                if (conditionDepth != 0) continue;
                if (tokens[op].text != "=" && tokens[op].text != "<=") continue;
                auto rhsEnd = op + 1;
                while (rhsEnd < bodyEnd && tokens[rhsEnd].text != ";") ++rhsEnd;
                if (rhsEnd == bodyEnd) continue;
                bool hasIdentifier = false, hasParameter = false, supported = true;
                for (auto rhs = op + 1; rhs < rhsEnd; ++rhs) {
                    const auto& token = tokens[rhs];
                    if (token.kind == parser::HdlTokenKind::Identifier) {
                        hasIdentifier = true;
                        hasParameter |= parameterNames.contains(token.text);
                        if (rhs + 1 < rhsEnd && tokens[rhs + 1].text == "(") supported = false;
                    }
                    if (token.text.starts_with("$") || token.text == ";" ||
                        token.text == "begin" || token.text == "end") supported = false;
                }
                std::vector<std::size_t> assignmentTargets;
                if (const auto target = simpleAssignmentTarget(tokens, bodyStart, op)) {
                    if (processTargets.contains(tokens[*target].text)) assignmentTargets.push_back(*target);
                } else if (op > bodyStart && tokens[op - 1].text == "}") {
                    // Native recursive collection visits reverse-ordered
                    // AST_CONCAT children, including nested concat roots.
                    auto cursor = op;
                    std::function<bool(unsigned)> collectLvalue = [&](unsigned depth) {
                        if (cursor <= bodyStart || depth > 64) return false;
                        --cursor;
                        if (tokens[cursor].kind == parser::HdlTokenKind::Identifier) {
                            assignmentTargets.push_back(cursor);
                            return true;
                        }
                        if (tokens[cursor].text != "}") return false;
                        if (!collectLvalue(depth + 1)) return false;
                        while (cursor > bodyStart && tokens[cursor - 1].text == ",") {
                            --cursor;
                            if (!collectLvalue(depth + 1)) return false;
                        }
                        if (cursor <= bodyStart || tokens[cursor - 1].text != "{") return false;
                        --cursor;
                        return true;
                    };
                    if (!collectLvalue(0)) assignmentTargets.clear();
                    for (const auto target : assignmentTargets)
                        processTargets.try_emplace(tokens[target].text, target);
                }
                if (assignmentTargets.empty()) continue;
                if (!supported) {
                    for (const auto target : assignmentTargets)
                        coverage.try_emplace(tokens[target].text, false);
                } else if (!hasIdentifier || hasParameter) {
                    for (const auto target : assignmentTargets) coverage[tokens[target].text] = true;
                } else {
                    // Each non-parameter RHS identifier inserts only the first
                    // absent target, then breaks. Do not eagerly seed every
                    // concat target: absent keys do not produce native reports.
                    for (auto rhs = op + 1; rhs < rhsEnd; ++rhs) {
                        if (tokens[rhs].kind != parser::HdlTokenKind::Identifier) continue;
                        for (const auto target : assignmentTargets) {
                            if (coverage.try_emplace(tokens[target].text, false).second) break;
                        }
                    }
                }
            }
            for (const auto& [name, token] : processTargets) {
                if (!coverage.contains(name) || coverage.at(name)) continue;
                emit(result, "GJB10157.7.1.2", source,
                     singleEdge ? tokens[index].line : tokens[bodyStart].line, 1,
                     "触发器" + name + (singleEdge ? "无异步复位或置位" : "无初值"));
            }
        };
        if (edges.size() == 1) {
            checkNativeCoverage(bodyStart, bodyEnd, true);
            index = bodyEnd - 1;
            continue;
        }

        auto resetIf = bodyStart;
        if (tokens[resetIf].text == "begin") {
            ++resetIf;
            if (resetIf + 1 < bodyEnd && tokens[resetIf].text == ":" &&
                tokens[resetIf + 1].kind == parser::HdlTokenKind::Identifier)
                resetIf += 2;
        }
        if (resetIf + 2 >= bodyEnd || tokens[resetIf].text != "if" ||
            tokens[resetIf + 1].text != "(") {
            index = bodyEnd - 1;
            continue;
        }
        const auto conditionEnd = closeParen(tokens, resetIf + 1);
        if (conditionEnd >= bodyEnd) {
            index = bodyEnd - 1;
            continue;
        }
        const auto resetCondition = condition(resetIf + 1, conditionEnd);
        if (!resetCondition || !edges.contains(resetCondition->first) ||
            edges.at(resetCondition->first) != resetCondition->second) {
            index = bodyEnd - 1;
            continue;
        }
        const auto resetBegin = conditionEnd + 1;
        const auto resetEnd = statementEnd(tokens, resetBegin);
        if (resetEnd >= bodyEnd || tokens[resetEnd].text != "else") {
            index = bodyEnd - 1;
            continue;
        }
        const auto dataBegin = resetEnd + 1;
        const auto dataEnd = statementEnd(tokens, dataBegin);
        if (dataEnd > bodyEnd) {
            index = bodyEnd - 1;
            continue;
        }
        std::function<void(std::size_t, std::size_t, unsigned, unsigned)> checkCandidates =
            [&](std::size_t begin, std::size_t end, unsigned blocks, unsigned maxBlocks) {
                if (begin >= end) return;
                if (tokens[begin].text == "begin") {
                    if (blocks >= maxBlocks) return;
                    auto child = begin + 1;
                    if (child + 1 < end && tokens[child].text == ":" &&
                        tokens[child + 1].kind == parser::HdlTokenKind::Identifier) child += 2;
                    while (child < end && tokens[child].text != "end") {
                        const auto next = statementEnd(tokens, child);
                        if (next <= child || next > end) break;
                        checkCandidates(child, next, blocks + 1, maxBlocks);
                        child = next;
                    }
                    return;
                }
                const auto& kind = tokens[begin].text;
                if (kind == "if" || kind == "case" || kind == "casex" || kind == "casez")
                    checkNativeCoverage(begin, end, false);
            };
        // The native output vector appends without deduplication: the first
        // pass permits two block ancestors, the second permits one. Direct
        // candidates therefore appear in both passes, preserving reports.
        checkCandidates(bodyStart, bodyEnd, 0, 2);
        checkCandidates(bodyStart, bodyEnd, 0, 1);

        std::map<std::string, std::size_t> earlierTargets;
        auto chainIf = resetIf;
        bool hasFinalDefault = false;
        std::size_t finalDefaultLine = 0;
        std::map<std::string, std::size_t> defaultTargets;
        while (chainIf + 2 < bodyEnd && tokens[chainIf].text == "if" &&
               tokens[chainIf + 1].text == "(") {
            const auto chainConditionEnd = closeParen(tokens, chainIf + 1);
            if (chainConditionEnd >= bodyEnd) break;
            const auto branchBegin = chainConditionEnd + 1;
            const auto branchEnd = statementEnd(tokens, branchBegin);
            if (branchEnd > bodyEnd) break;
            for (const auto& [name, token] : targets(branchBegin, branchEnd))
                earlierTargets.try_emplace(name, token);
            if (branchEnd >= bodyEnd || tokens[branchEnd].text != "else" ||
                branchEnd + 1 >= bodyEnd) break;
            const auto next = branchEnd + 1;
            if (tokens[next].text == "if") {
                chainIf = next;
                continue;
            }
            const auto finalEnd = statementEnd(tokens, next);
            if (finalEnd > bodyEnd) break;
            defaultTargets = targets(next, finalEnd);
            finalDefaultLine = tokens[branchEnd].line;
            for (const auto& [name, token] : defaultTargets) {
                if (tokens[token].line <= finalDefaultLine)
                    earlierTargets.try_emplace(name, token);
            }
            hasFinalDefault = true;
            break;
        }
        if (hasFinalDefault) {
            for (const auto& [name, token] : defaultTargets) {
                if (earlierTargets.contains(name)) continue;
                emit(result, "GJB10157.7.1.1", source,
                     tokens[token].line, 1,
                     "always语句中混合使用有复位和无复位的触发器：触发器“" +
                         name + "”未进行复位");
            }
        }
        index = bodyEnd - 1;
    }
}

void checkInternalVerilogTristate(
    AnalysisResult& result, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens) {
    for (const auto& unit : result.structure) {
        if (unit.kind != parser::DesignUnitKind::VerilogModule ||
            unit.location.file.lexically_normal() != source.path().lexically_normal()) continue;
        std::set<std::string> boundaryTargets;
        for (const auto& port : unit.ports)
            if (port.direction == parser::PortDirection::Output ||
                port.direction == parser::PortDirection::Inout)
                boundaryTargets.insert(port.name);

        auto module = tokens.size();
        for (std::size_t index = 0; index + 1 < tokens.size(); ++index) {
            if (tokens[index].text == "module" && tokens[index + 1].text == unit.name &&
                tokens[index + 1].line == unit.location.line) {
                module = index;
                break;
            }
        }
        if (module == tokens.size()) continue;
        auto moduleEnd = module + 2;
        while (moduleEnd < tokens.size() && tokens[moduleEnd].text != "endmodule") ++moduleEnd;

        for(const auto& assignment:detail::verilogContinuousAssignments(
                tokens,module+2,moduleEnd,source.content())) {
            const auto equal=assignment.equal,end=assignment.end;
            const auto target=simpleAssignmentTarget(tokens,assignment.begin,equal);
            // A hierarchical/special prefix is not the local suffix name.
            if(!target||*target!=assignment.begin||boundaryTargets.contains(tokens[*target].text))continue;
            const detail::VerilogTristateMuxParser muxParser(tokens);
            const auto mux=muxParser.parse(equal+1,end);
            if ((mux&&mux->explicitZData)||muxParser.explicitZConnection(equal+1,end))
                emit(result, "GJB10157.7.3.2", source,
                     tokens[*target].line, tokens[*target].column,
                     "内部信号 " + tokens[*target].text + " 使用了三态 Z 驱动");
        }
    }
}

void checkCombinationalTristateEnable(
    AnalysisResult& result, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens,const ExpandedWidthProject& widthProject) {
    for (const auto& unit : result.structure) {
        if (unit.kind != parser::DesignUnitKind::VerilogModule ||
            unit.location.file.lexically_normal() != source.path().lexically_normal()) continue;
        std::size_t module = tokens.size();
        for (std::size_t index = 0; index + 1 < tokens.size(); ++index) {
            if (tokens[index].text == "module" && tokens[index + 1].text == unit.name &&
                tokens[index + 1].line == unit.location.line) {
                module = index;
                break;
            }
        }
        if (module == tokens.size()) continue;
        auto moduleEnd = module + 2;
        while (moduleEnd < tokens.size() && tokens[moduleEnd].text != "endmodule") ++moduleEnd;

        const auto assignments=detail::verilogContinuousAssignments(tokens,module+2,moduleEnd,source.content());
        const VerilogConstantExpressions symbols(tokens);
        detail::NativeVerilogInteger fold(tokens,symbols);
        const auto index=[&](std::size_t begin,std::size_t end)->std::optional<std::int64_t> {
            // The recovered integer domain resolves immutable localparams;
            // overridable parameters, dynamic names and opaque calls stay unknown.
            const auto value=fold.evaluate(begin,end);
            if(!value||value->width==0||value->width>64)return {};
            if(value->negative()) {
                const auto bits=value->width==64?value->bits:value->bits|(~std::uint64_t{0}<<value->width);
                const auto signedValue=std::bit_cast<std::int64_t>(bits);
                if(signedValue<std::numeric_limits<std::int32_t>::min())return {};
                return signedValue;
            }
            if(value->bits>static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max()))return {};
            return static_cast<std::int64_t>(value->bits);
        };
        std::set<std::string> signedSignals,unsupportedSignals;
        auto ranges=nativeTristateSignalRanges(unit,source,tokens,widthProject.allowDefaults(unit.name),&signedSignals,&unsupportedSignals);
        std::set<std::string> scalars;
        for(const auto& [name,range]:ranges)if(range.first==range.second)scalars.insert(name);
        // Confidence guard for the new constant-reduction adapter. The
        // native optimizer receives elaborated ownership; a lexical assign
        // token inside a process/generated scope does not establish it.
        std::set<std::string> opaqueConstantSources=unsupportedSignals;
        std::vector<std::pair<std::size_t,std::size_t>> opaqueScopes;
        std::size_t controls=0;bool opaqueLifetime=false;
        for(auto at=module+2;at<moduleEnd;++at) {
            const auto& word=tokens[at].text;
            controls+=word=="if"||word=="for"||word=="while"||word=="repeat";
            opaqueLifetime|=word=="fork"||word=="wait"||word=="force"||word=="release"||word=="disable"||word=="forever";
        }
        if(controls>64||opaqueLifetime)opaqueScopes.emplace_back(module+2,moduleEnd);
        else for(auto at=module+2;at<moduleEnd;) {
            const auto& word=tokens[at].text;
            if(word=="function"||word=="task"||word=="class"||word=="generate") {
                const auto closing=word=="function"?"endfunction":word=="task"?"endtask":word=="class"?"endclass":"endgenerate";
                auto end=at+1;int depth=1;
                while(end<moduleEnd&&depth){if(tokens[end].text==word)++depth;else if(tokens[end].text==closing)--depth;++end;}
                opaqueScopes.emplace_back(at,end);at=end;continue;
            }
            if(word=="always"||word=="always_comb"||word=="always_ff"||word=="always_latch"||word=="initial"||word=="final") {
                auto body=at+1;
                if(body<moduleEnd&&tokens[body].text=="@") {
                    ++body;
                    if(body<moduleEnd&&tokens[body].text=="(")body=std::min(moduleEnd,closeParen(tokens,body)+1);
                    else if(body<moduleEnd)++body;
                }
                const bool opaquePrefix=body<moduleEnd&&(tokens[body].text=="#"||tokens[body].text=="repeat");
                const auto end=opaquePrefix?moduleEnd:std::min(moduleEnd,statementEnd(tokens,body));
                opaqueScopes.emplace_back(at,end);at=std::max(at+1,end);continue;
            }
            if(word=="if"||word=="case"||word=="casex"||word=="casez"||word=="for"||word=="while"||word=="repeat"||word=="begin") {
                const auto end=std::min(moduleEnd,statementEnd(tokens,at));
                opaqueScopes.emplace_back(at,end);at=std::max(at+1,end);continue;
            }
            ++at;
        }
        const auto opaqueAt=[&](std::size_t at){return std::any_of(opaqueScopes.begin(),opaqueScopes.end(),[&](const auto& span){return span.first<=at&&at<span.second;});};
        for(const auto& assignment:assignments)if(opaqueAt(assignment.begin))
            for(auto at=assignment.begin;at<assignment.equal;++at)
                if(ranges.contains(tokens[at].text))opaqueConstantSources.insert(tokens[at].text);
        for(auto at=module+2;at<moduleEnd;++at) {
            if(!ranges.contains(tokens[at].text))continue;
            auto next=at+1;
            while(next<moduleEnd&&tokens[next].text=="[") {
                int depth=1;++next;
                while(next<moduleEnd&&depth){if(tokens[next].text=="[")++depth;else if(tokens[next].text=="]")--depth;++next;}
            }
            if(next>=moduleEnd||(tokens[next].text!="="&&tokens[next].text!="<="&&tokens[next].text!="++"&&tokens[next].text!="--"))continue;
            const bool knownAssign=std::any_of(assignments.begin(),assignments.end(),[&](const auto& a){return a.begin<=at&&at<a.equal&&!opaqueAt(a.begin);});
            if(!knownAssign)opaqueConstantSources.insert(tokens[at].text);
        }
        for(const auto& port:unit.ports)if(port.direction!=parser::PortDirection::Output)
            opaqueConstantSources.insert(port.name);
        for(const auto& instance:unit.instances) {
            bool unresolvedActual=instance.hasWildcardConnection;
            for(const auto& port:instance.namedConnections) {
                if(!port.actualIdentifier.empty())opaqueConstantSources.insert(port.actualIdentifier);
                else unresolvedActual|=port.actualConnected;
            }
            for(const auto& port:instance.positionalConnections) {
                if(!port.actualIdentifier.empty())opaqueConstantSources.insert(port.actualIdentifier);
                else unresolvedActual|=port.actualConnected;
            }
            if(unresolvedActual)for(const auto& [name,range]:ranges){(void)range;opaqueConstantSources.insert(name);}
        }
        detail::VerilogTristateEnableGraph graph(tokens,index,std::move(scalars),std::move(ranges),std::move(signedSignals),std::move(opaqueConstantSources));
        for(const auto& assignment:assignments)graph.add(assignment);

        std::set<std::size_t> reported;
        for (const auto& assignment : assignments) {
            const auto mux=detail::VerilogTristateMuxParser(tokens).parse(assignment.equal+1,assignment.end);
            if(!mux||!mux->explicitZData)continue;
            for (const auto origin : graph.origins(mux->conditionBegin,mux->question)) {
                const auto& target=tokens[origin];
                if(!reported.insert(origin).second)continue;
                emit(result, "GJB10157.7.3.1", source, target.line, target.column,
                     "组合逻辑输出 " + target.text + " 被用作三态缓冲器使能");
            }
        }
    }
}

void checkLatchMixedWithCombinationalLogic(
    AnalysisResult& result, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens) {
    for (const auto& unit : result.structure) {
        if (unit.kind != parser::DesignUnitKind::VerilogModule ||
            unit.location.file.lexically_normal() != source.path().lexically_normal()) continue;
        std::size_t module = tokens.size();
        for (std::size_t index = 0; index + 1 < tokens.size(); ++index) {
            if (tokens[index].text == "module" && tokens[index + 1].text == unit.name &&
                tokens[index + 1].line == unit.location.line) {
                module = index;
                break;
            }
        }
        if (module == tokens.size()) continue;
        auto moduleEnd = module + 2;
        while (moduleEnd < tokens.size() && tokens[moduleEnd].text != "endmodule") ++moduleEnd;

        for (auto index = module + 2; index < moduleEnd; ++index) {
            const auto& word = tokens[index].text;
            if (word != "always" && word != "always_comb") continue;
            auto body = index + 1;
            bool sequential = false;
            if (word == "always") {
                if (body >= moduleEnd || tokens[body].text != "@") continue;
                ++body;
                if (body < moduleEnd && tokens[body].text == "*") {
                    ++body;
                } else if (body < moduleEnd && tokens[body].text == "(") {
                    const auto close = closeParen(tokens, body);
                    if (close >= moduleEnd) continue;
                    for (auto event = body + 1; event < close; ++event)
                        sequential |= tokens[event].text == "posedge" ||
                                      tokens[event].text == "negedge";
                    body = close + 1;
                } else continue;
            }
            const auto end = statementEnd(tokens, body);
            if (sequential || end > moduleEnd) continue;

            std::map<std::string, std::size_t> targets;
            std::set<std::string> latchTargets;
            auto segment = body;
            int round = 0;
            for (auto cursor = body; cursor < end; ++cursor) {
                if (tokens[cursor].text == "(") { ++round; continue; }
                if (tokens[cursor].text == ")") { --round; continue; }
                if (tokens[cursor].text == ";") {
                    segment = cursor + 1;
                    continue;
                }
                if (round != 0) continue;
                if (tokens[cursor].text != "=" && tokens[cursor].text != "<=") continue;
                const auto target = simpleAssignmentTarget(tokens, segment, cursor);
                auto rhsEnd = cursor + 1;
                while (rhsEnd < end && tokens[rhsEnd].text != ";") ++rhsEnd;
                if (target) {
                    const auto& targetToken = tokens[*target];
                    targets.try_emplace(targetToken.text, *target);
                    for (auto rhs = cursor + 1; rhs < rhsEnd; ++rhs)
                        if (tokens[rhs].kind == parser::HdlTokenKind::Identifier &&
                            tokens[rhs].text == targetToken.text)
                            latchTargets.insert(targetToken.text);
                }
                cursor = rhsEnd == end ? cursor : rhsEnd;
                segment = cursor + 1;
            }

            for (const auto& violation : result.violations) {
                if (violation.ruleId != "RTL-LATCH-INFERRED" ||
                    violation.file.lexically_normal() != source.path().lexically_normal() ||
                    violation.line != tokens[index].line || !violation.signal) continue;
                latchTargets.insert(*violation.signal);
            }
            if (latchTargets.empty()) {
                index = end == 0 ? index : end - 1;
                continue;
            }
            for (const auto& [name, token] : targets) {
                if (latchTargets.contains(name)) continue;
                emit(result, "GJB10157.7.2.3", source,
                     tokens[token].line, tokens[token].column,
                     "组合过程将锁存器与其他组合逻辑目标混合描述：" + name);
            }
            index = end == 0 ? index : end - 1;
        }
    }
}

void checkAsyncResetConnectedToNonResetUse(
    AnalysisResult& result, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens) {
    const auto resetFormal = [](std::string name) {
        name = lower(std::move(name));
        return name.find("reset") != std::string::npos ||
            name.find("rst") != std::string::npos ||
            name.find("preset") != std::string::npos ||
            name.find("clear") != std::string::npos ||
            name.find("clr") != std::string::npos || name == "set" ||
            name.starts_with("set_") || name.ends_with("_set") ||
            name.find("_set_") != std::string::npos;
    };

    for (const auto& unit : result.structure) {
        if (unit.kind != parser::DesignUnitKind::VerilogModule ||
            unit.location.file.lexically_normal() != source.path().lexically_normal()) continue;
        std::set<std::string> asynchronousResets;
        for (const auto& reset : unit.resets)
            if (reset.asynchronousObserved) asynchronousResets.insert(reset.signal);
        if (asynchronousResets.empty()) continue;

        std::size_t module = tokens.size();
        for (std::size_t i = 0; i + 1 < tokens.size(); ++i) {
            if (tokens[i].text == "module" && tokens[i + 1].text == unit.name &&
                tokens[i + 1].line == unit.location.line) {
                module = i;
                break;
            }
        }
        if (module == tokens.size()) continue;
        auto moduleEnd = module + 2;
        while (moduleEnd < tokens.size() && tokens[moduleEnd].text != "endmodule") ++moduleEnd;

        std::set<std::size_t> reported;
        const auto report = [&](std::size_t token) {
            if (!reported.insert(token).second) return;
            emit(result, "GJB10157.6.2.1", source, tokens[token].line, 1,
                 "异步复位/置位信号" + tokens[token].text +
                     "连接到非复位/置位端口");
        };
        const auto resetsInRange = [&](std::size_t begin, std::size_t end) {
            std::vector<std::size_t> matches;
            for (auto index = begin; index < end; ++index)
                if (tokens[index].kind == parser::HdlTokenKind::Identifier &&
                    asynchronousResets.contains(tokens[index].text))
                    matches.push_back(index);
            return matches;
        };

        for (auto index = module + 2; index < moduleEnd; ++index) {
            if (tokens[index].text != "assign") continue;
            auto end = index + 1;
            int round = 0, square = 0, brace = 0;
            for (; end < moduleEnd; ++end) {
                const auto& text = tokens[end].text;
                if (text == "(") ++round;
                else if (text == ")") --round;
                else if (text == "[") ++square;
                else if (text == "]") --square;
                else if (text == "{") ++brace;
                else if (text == "}") --brace;
                if (round == 0 && square == 0 && brace == 0 && text == ";") break;
            }
            std::size_t equal = end;
            round = square = brace = 0;
            for (auto cursor = index + 1; cursor < end; ++cursor) {
                const auto& text = tokens[cursor].text;
                if (text == "(") ++round;
                else if (text == ")") --round;
                else if (text == "[") ++square;
                else if (text == "]") --square;
                else if (text == "{") ++brace;
                else if (text == "}") --brace;
                else if (round == 0 && square == 0 && brace == 0 && text == "=") {
                    equal = cursor;
                    break;
                }
            }
            const auto target = simpleAssignmentTarget(tokens, index + 1, equal);
            if (target && equal < end && !asynchronousResets.contains(tokens[*target].text))
                for (const auto reset : resetsInRange(equal + 1, end)) report(reset);
            index = end == moduleEnd ? index : end;
        }

        for (auto index = module + 2; index < moduleEnd; ++index) {
            const auto& word = tokens[index].text;
            if (word != "always" && word != "always_comb" && word != "always_latch") continue;
            auto body = index + 1;
            if (word == "always") {
                if (body >= moduleEnd || tokens[body].text != "@") continue;
                ++body;
                if (body < moduleEnd && tokens[body].text == "*") ++body;
                else if (body < moduleEnd && tokens[body].text == "(") {
                    const auto close = closeParen(tokens, body);
                    if (close >= moduleEnd) continue;
                    body = close + 1;
                } else continue;
            }
            const auto end = statementEnd(tokens, body);
            if (end > moduleEnd) continue;
            for (auto op = body; op < end; ++op) {
                if (tokens[op].text != "=" && tokens[op].text != "<=") continue;
                const auto target = simpleAssignmentTarget(tokens, body, op);
                auto rhsEnd = op + 1;
                while (rhsEnd < end && tokens[rhsEnd].text != ";") ++rhsEnd;
                if (target && !asynchronousResets.contains(tokens[*target].text))
                    for (const auto reset : resetsInRange(op + 1, rhsEnd)) report(reset);
                op = rhsEnd == end ? op : rhsEnd;
            }
            index = end == 0 ? index : end - 1;
        }

        for (const auto& instance : unit.instances) {
            for (const auto& connection : instance.namedConnections) {
                if (!connection.actualConnected || resetFormal(connection.formal)) continue;
                auto formal = moduleEnd;
                for (auto index = module + 2; index < moduleEnd; ++index) {
                    if (tokens[index].line == connection.location.line &&
                        tokens[index].column == connection.location.column) {
                        formal = index;
                        break;
                    }
                }
                if (formal == moduleEnd || formal + 1 >= moduleEnd ||
                    tokens[formal + 1].text != "(") continue;
                const auto close = closeParen(tokens, formal + 1);
                if (close >= moduleEnd) continue;
                for (const auto reset : resetsInRange(formal + 2, close)) report(reset);
            }
        }
    }
}

void checkSynchronousUseOfAsynchronousReset(
    AnalysisResult& result, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens) {
    for (const auto& unit : result.structure) {
        if (unit.kind != parser::DesignUnitKind::VerilogModule ||
            unit.location.file.lexically_normal() != source.path().lexically_normal()) continue;
        std::set<std::string> asynchronousControls;
        for (const auto& reset : unit.resets)
            if (reset.asynchronousObserved) asynchronousControls.insert(reset.signal);
        if (asynchronousControls.empty()) continue;

        std::size_t module = tokens.size();
        for (std::size_t index = 0; index + 1 < tokens.size(); ++index) {
            if (tokens[index].text == "module" && tokens[index + 1].text == unit.name &&
                tokens[index + 1].line == unit.location.line) {
                module = index;
                break;
            }
        }
        if (module == tokens.size()) continue;
        auto moduleEnd = module + 2;
        while (moduleEnd < tokens.size() && tokens[moduleEnd].text != "endmodule") ++moduleEnd;

        for (auto process = module + 2; process < moduleEnd; ++process) {
            if (tokens[process].text != "always" && tokens[process].text != "always_ff")
                continue;
            if (process + 2 >= moduleEnd || tokens[process + 1].text != "@" ||
                tokens[process + 2].text != "(") continue;
            const auto eventEnd = closeParen(tokens, process + 2);
            if (eventEnd >= moduleEnd) continue;
            const auto edgeCount = std::count_if(
                tokens.begin() + static_cast<std::ptrdiff_t>(process + 3),
                tokens.begin() + static_cast<std::ptrdiff_t>(eventEnd),
                [](const auto& token) {
                    return token.text == "posedge" || token.text == "negedge";
                });
            const auto bodyEnd = statementEnd(tokens, eventEnd + 1);
            if (bodyEnd > moduleEnd || edgeCount != 1) {
                process = bodyEnd > 0 && bodyEnd <= moduleEnd ? bodyEnd - 1 : process;
                continue;
            }

            std::size_t firstConditionControl = bodyEnd;
            for (auto token = eventEnd + 1; token + 1 < bodyEnd; ++token) {
                const auto& word = tokens[token].text;
                if ((word == "if" || word == "while" || word == "for") &&
                    tokens[token + 1].text == "(") {
                    firstConditionControl = token;
                    break;
                }
            }
            if (firstConditionControl != bodyEnd &&
                tokens[firstConditionControl].text == "if") {
                const auto conditionEnd = closeParen(tokens, firstConditionControl + 1);
                if (conditionEnd < bodyEnd) {
                    for (auto token = firstConditionControl + 2;
                         token < conditionEnd; ++token) {
                        if (tokens[token].kind != parser::HdlTokenKind::Identifier ||
                            !asynchronousControls.contains(tokens[token].text)) continue;
                        emit(result, "GJB10157.6.2.2", source, tokens[token].line, 1,
                             tokens[token].text + "同时作为了异步复位和同步复位",
                             tokens[token].text);
                    }
                }
            }
            process = bodyEnd == 0 ? process : bodyEnd - 1;
        }
    }
}

void checkClockUsedAsData(AnalysisResult& result,
                          const core::SourceFile& source,
                          const std::vector<parser::HdlToken>& tokens) {
    for (const auto& unit : result.structure) {
        if (unit.kind != parser::DesignUnitKind::VerilogModule ||
            unit.location.file.lexically_normal() != source.path().lexically_normal()) continue;
        std::set<std::string> clocks;
        for (const auto& process : unit.sequentialProcesses)
            for (const auto& event : process.clockEvents)
                clocks.insert(event.signal);
        if (clocks.empty()) continue;

        std::size_t module = tokens.size();
        for (std::size_t index = 0; index + 1 < tokens.size(); ++index) {
            if (tokens[index].text == "module" && tokens[index + 1].text == unit.name &&
                tokens[index + 1].line == unit.location.line) {
                module = index;
                break;
            }
        }
        if (module == tokens.size()) continue;
        auto moduleEnd = module + 2;
        while (moduleEnd < tokens.size() && tokens[moduleEnd].text != "endmodule") ++moduleEnd;

        const auto directRhsIdentifier = [&](std::size_t begin, std::size_t end)
            -> std::optional<std::size_t> {
            while (begin < end && tokens[begin].text == "(" &&
                   closeParen(tokens, begin) + 1 == end) {
                ++begin;
                --end;
            }
            if (begin >= end || tokens[begin].kind != parser::HdlTokenKind::Identifier)
                return std::nullopt;
            auto cursor = begin + 1;
            while (cursor < end && tokens[cursor].text == "[") {
                int depth = 1;
                for (++cursor; cursor < end && depth != 0; ++cursor) {
                    if (tokens[cursor].text == "[") ++depth;
                    else if (tokens[cursor].text == "]") --depth;
                }
                if (depth != 0) return std::nullopt;
            }
            return cursor == end ? std::optional<std::size_t>{begin} : std::nullopt;
        };

        for (auto index = module + 2; index < moduleEnd; ++index) {
            if (tokens[index].text != "always" || index + 2 >= moduleEnd ||
                tokens[index + 1].text != "@") continue;
            auto firstEvent = index + 2;
            auto body = moduleEnd;
            if (tokens[firstEvent].text == "(") {
                const auto close = closeParen(tokens, firstEvent);
                if (close >= moduleEnd) continue;
                ++firstEvent;
                body = close + 1;
            } else if (firstEvent + 1 < moduleEnd) {
                body = firstEvent + 2;
            }
            if (firstEvent >= moduleEnd ||
                (tokens[firstEvent].text != "posedge" &&
                 tokens[firstEvent].text != "negedge")) continue;
            const auto end = statementEnd(tokens, body);
            if (end > moduleEnd) continue;

            int round = 0;
            for (auto op = body; op < end; ++op) {
                if (tokens[op].text == "(") { ++round; continue; }
                if (tokens[op].text == ")") { --round; continue; }
                if (round != 0 ||
                    (tokens[op].text != "=" && tokens[op].text != "<=")) continue;
                if (!simpleAssignmentTarget(tokens, body, op)) continue;
                auto rhsEnd = op + 1;
                int rhsRound = 0, square = 0, brace = 0;
                for (; rhsEnd < end; ++rhsEnd) {
                    const auto& text = tokens[rhsEnd].text;
                    if (text == "(") ++rhsRound;
                    else if (text == ")") --rhsRound;
                    else if (text == "[") ++square;
                    else if (text == "]") --square;
                    else if (text == "{") ++brace;
                    else if (text == "}") --brace;
                    else if (text == ";" && rhsRound == 0 && square == 0 && brace == 0)
                        break;
                }
                const auto identifier = directRhsIdentifier(op + 1, rhsEnd);
                if (identifier && clocks.contains(tokens[*identifier].text))
                    emit(result, "GJB10157.6.1.2", source,
                         tokens[*identifier].line, 1,
                         "时钟" + tokens[*identifier].text + "驱动非时钟引脚.");
                op = rhsEnd == end ? op : rhsEnd;
            }
            index = end == 0 ? index : end - 1;
        }
    }
}

void checkCombinationalOutputUsedAsClock(
    AnalysisResult& result, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens) {
    for (const auto& unit : result.structure) {
        if (unit.kind != parser::DesignUnitKind::VerilogModule ||
            unit.location.file.lexically_normal() != source.path().lexically_normal()) continue;
        std::set<std::string> clocks;
        for (const auto& clock : unit.clocks) clocks.insert(clock.signal);
        if (clocks.empty()) continue;

        std::size_t module = tokens.size();
        for (std::size_t i = 0; i + 1 < tokens.size(); ++i) {
            if (tokens[i].text == "module" && tokens[i + 1].text == unit.name &&
                tokens[i + 1].line == unit.location.line) {
                module = i;
                break;
            }
        }
        if (module == tokens.size()) continue;
        auto moduleEnd = module + 2;
        while (moduleEnd < tokens.size() && tokens[moduleEnd].text != "endmodule") ++moduleEnd;

        std::set<std::string> reported;
        const auto report = [&](std::size_t target, std::string_view driver) {
            const auto& token = tokens[target];
            if (!clocks.contains(token.text) ||
                !reported.insert(token.text).second) return;
            (void)driver;
            emit(result, "GJB10157.6.1.3", source, token.line, 1,
                 "禁止将组合逻辑的输出" + token.text + "作为时钟信号");
        };

        for (auto index = module + 2; index < moduleEnd; ++index) {
            if (tokens[index].text == "assign") {
                auto end = index + 1;
                int round = 0, square = 0, brace = 0;
                for (; end < moduleEnd; ++end) {
                    const auto& text = tokens[end].text;
                    if (text == "(") ++round;
                    else if (text == ")") --round;
                    else if (text == "[") ++square;
                    else if (text == "]") --square;
                    else if (text == "{") ++brace;
                    else if (text == "}") --brace;
                    if (round == 0 && square == 0 && brace == 0 && text == ";") break;
                }
                std::size_t equal = end;
                round = square = brace = 0;
                for (auto cursor = index + 1; cursor < end; ++cursor) {
                    const auto& text = tokens[cursor].text;
                    if (text == "(") ++round;
                    else if (text == ")") --round;
                    else if (text == "[") ++square;
                    else if (text == "]") --square;
                    else if (text == "{") ++brace;
                    else if (text == "}") --brace;
                    else if (round == 0 && square == 0 && brace == 0 && text == "=") {
                        equal = cursor;
                        break;
                    }
                }
                const auto target = simpleAssignmentTarget(tokens, index + 1, equal);
                if (target && equal < end &&
                    !nativeDirectIdentifierRhs(tokens, equal + 1, end))
                    report(*target, "输出");
                index = end == moduleEnd ? index : end;
                continue;
            }

            const auto& word = tokens[index].text;
            if (word != "always" && word != "always_comb" && word != "always_latch") continue;
            auto body = index + 1;
            bool sequential = false;
            if (word == "always") {
                if (body >= moduleEnd || tokens[body].text != "@") continue;
                ++body;
                if (body < moduleEnd && tokens[body].text == "*") {
                    ++body;
                } else if (body < moduleEnd && tokens[body].text == "(") {
                    const auto close = closeParen(tokens, body);
                    if (close >= moduleEnd) continue;
                    for (auto event = body + 1; event < close; ++event)
                        sequential |= tokens[event].text == "posedge" ||
                                      tokens[event].text == "negedge";
                    body = close + 1;
                } else continue;
            }
            const auto end = statementEnd(tokens, body);
            if (end > moduleEnd) continue;
            if (!sequential) {
                auto segment = body;
                for (auto cursor = body; cursor < end; ++cursor) {
                    if (tokens[cursor].text == ";") {
                        segment = cursor + 1;
                        continue;
                    }
                    if (tokens[cursor].text != "=" && tokens[cursor].text != "<=") continue;
                    if (const auto target = simpleAssignmentTarget(tokens, segment, cursor))
                        report(*target, "输出");
                }
            }
            index = end == 0 ? index : end - 1;
        }
    }
}

void checkCombinationalOutputUsedAsAsyncReset(
    AnalysisResult& result, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens) {
    for (const auto& unit : result.structure) {
        if (unit.kind != parser::DesignUnitKind::VerilogModule ||
            unit.location.file.lexically_normal() != source.path().lexically_normal()) continue;
        std::set<std::string> asynchronousResets;
        for (const auto& reset : unit.resets)
            if (reset.asynchronousObserved) asynchronousResets.insert(reset.signal);
        if (asynchronousResets.empty()) continue;

        std::size_t module = tokens.size();
        for (std::size_t i = 0; i + 1 < tokens.size(); ++i) {
            if (tokens[i].text == "module" && tokens[i + 1].text == unit.name &&
                tokens[i + 1].line == unit.location.line) {
                module = i;
                break;
            }
        }
        if (module == tokens.size()) continue;
        auto moduleEnd = module + 2;
        while (moduleEnd < tokens.size() && tokens[moduleEnd].text != "endmodule") ++moduleEnd;

        struct ResetDriver {
            std::size_t targetToken{};
            std::optional<std::string> aliasSource;
        };
        std::map<std::string, std::vector<ResetDriver>> drivers;
        // The native visited tree deduplicates relation names, not driver AST
        // nodes. Every distinct non-alias assignment matched for a visited
        // name reaches diagnostic construction, even when two assignments
        // share one physical line. Deduplicate only the source assignment
        // token in case multiple alias paths converge on it.
        std::set<std::size_t> reported;
        const auto report = [&](std::size_t target) {
            const auto& token = tokens[target];
            if (!reported.insert(target).second) return;
            const auto message = "异步复位" + token.text + "用组合逻辑驱动";
            emit(result, "GJB10157.6.2.3", source, token.line, 1, message);
            emit(result, "GJB10157.6.2.7", source, token.line, 1, message);
        };

        for (auto index = module + 2; index < moduleEnd; ++index) {
            if (tokens[index].text == "assign") {
                auto end = index + 1;
                int round = 0, square = 0, brace = 0;
                for (; end < moduleEnd; ++end) {
                    const auto& text = tokens[end].text;
                    if (text == "(") ++round;
                    else if (text == ")") --round;
                    else if (text == "[") ++square;
                    else if (text == "]") --square;
                    else if (text == "{") ++brace;
                    else if (text == "}") --brace;
                    if (round == 0 && square == 0 && brace == 0 && text == ";") break;
                }
                std::size_t equal = end;
                round = square = brace = 0;
                for (auto cursor = index + 1; cursor < end; ++cursor) {
                    const auto& text = tokens[cursor].text;
                    if (text == "(") ++round;
                    else if (text == ")") --round;
                    else if (text == "[") ++square;
                    else if (text == "]") --square;
                    else if (text == "{") ++brace;
                    else if (text == "}") --brace;
                    else if (round == 0 && square == 0 && brace == 0 && text == "=") {
                        equal = cursor;
                        break;
                    }
                }
                const auto target = simpleAssignmentTarget(tokens, index + 1, equal);
                if (target && equal < end) {
                    drivers[tokens[*target].text].push_back(
                        {*target, nativeResetAliasSource(tokens, equal + 1, end)});
                }
                index = end == moduleEnd ? index : end;
                continue;
            }

            const auto& word = tokens[index].text;
            if (word != "always" && word != "always_comb" && word != "always_latch") continue;
            auto body = index + 1;
            bool sequential = false;
            if (word == "always") {
                if (body >= moduleEnd || tokens[body].text != "@") continue;
                ++body;
                if (body < moduleEnd && tokens[body].text == "*") {
                    ++body;
                } else if (body < moduleEnd && tokens[body].text == "(") {
                    const auto close = closeParen(tokens, body);
                    if (close >= moduleEnd) continue;
                    for (auto event = body + 1; event < close; ++event)
                        sequential |= tokens[event].text == "posedge" ||
                                      tokens[event].text == "negedge";
                    body = close + 1;
                } else continue;
            }
            const auto end = statementEnd(tokens, body);
            if (end > moduleEnd) continue;
            if (!sequential) {
                auto segment = body;
                for (auto cursor = body; cursor < end; ++cursor) {
                    if (tokens[cursor].text == ";") {
                        segment = cursor + 1;
                        continue;
                    }
                    if (tokens[cursor].text != "=" && tokens[cursor].text != "<=") continue;
                    if (const auto target = simpleAssignmentTarget(tokens, segment, cursor)) {
                        // The native alias exemption is confined to AST_ASSIGN
                        // continuous assignments.  AST_ASSIGN_EQ/LE collected
                        // below an edge-free AST_ALWAYS remains reportable.
                        drivers[tokens[*target].text].push_back(
                            {*target, std::nullopt});
                    }
                }
            }
            index = end == 0 ? index : end - 1;
        }

        std::vector<std::string> pending(asynchronousResets.begin(), asynchronousResets.end());
        std::set<std::string> visited;
        while (!pending.empty()) {
            auto signal = std::move(pending.back());
            pending.pop_back();
            if (!visited.insert(signal).second) continue;
            const auto found = drivers.find(signal);
            if (found == drivers.end()) continue;
            for (const auto& driver : found->second) {
                if (driver.aliasSource) pending.push_back(*driver.aliasSource);
                else report(driver.targetToken);
            }
        }
    }
}

void checkMixedClockEdges(AnalysisResult& result, const core::SourceFile& source,
                          const std::vector<parser::HdlToken>& tokens) {
    for (const auto& unit : result.structure) {
        if (unit.kind != parser::DesignUnitKind::VerilogModule ||
            unit.location.file.lexically_normal() != source.path().lexically_normal()) continue;
        std::size_t module = tokens.size();
        for (std::size_t i = 0; i + 1 < tokens.size(); ++i) {
            if (tokens[i].text == "module" && tokens[i + 1].text == unit.name &&
                tokens[i + 1].line == unit.location.line) {
                module = i;
                break;
            }
        }
        if (module == tokens.size()) continue;
        auto moduleEnd = module + 2;
        while (moduleEnd < tokens.size() && tokens[moduleEnd].text != "endmodule") ++moduleEnd;

        struct Alias { std::string source; bool inverted; };
        std::map<std::string, Alias> aliases;
        for (auto index = module + 2; index + 4 < moduleEnd; ++index) {
            if (tokens[index].text != "assign" ||
                tokens[index + 1].kind != parser::HdlTokenKind::Identifier ||
                tokens[index + 2].text != "=") continue;
            auto rhs = index + 3;
            bool inverted = false;
            if (rhs < moduleEnd && tokens[rhs].text == "~") {
                inverted = true;
                ++rhs;
            }
            if (rhs + 1 >= moduleEnd ||
                tokens[rhs].kind != parser::HdlTokenKind::Identifier ||
                tokens[rhs + 1].text != ";") continue;
            aliases[tokens[index + 1].text] = {tokens[rhs].text, inverted};
            index = rhs + 1;
        }

        const auto canonical = [&](const std::string& signal, bool rising) {
            std::string root = signal;
            bool effectiveRising = rising;
            std::set<std::string> visited;
            while (visited.insert(root).second) {
                const auto alias = aliases.find(root);
                if (alias == aliases.end()) break;
                if (alias->second.inverted) effectiveRising = !effectiveRising;
                root = alias->second.source;
            }
            return std::pair{root, effectiveRising};
        };

        struct EdgeEndpoints {
            std::optional<core::SourceLocation> rising;
            std::optional<core::SourceLocation> falling;
        };
        std::map<std::string, EdgeEndpoints> endpoints;
        for (const auto& clock : unit.clocks) {
            const auto [root, rising] = canonical(clock.signal, clock.risingEdge);
            auto& family = endpoints[root];
            auto& endpoint = rising ? family.rising : family.falling;
            if (!endpoint) endpoint = clock.location;
        }
        for (const auto& [root, family] : endpoints) {
            if (!family.rising || !family.falling) continue;
            std::array locations{*family.rising, *family.falling};
            std::ranges::sort(locations, {}, [](const auto& location) {
                return std::tuple{location.line, location.column};
            });
            const auto message = "时钟" + root + "不能同时使用上升沿和下降沿";
            for (const auto& location : locations)
                emit(result, "GJB10157.6.1.4", source,
                     location.line, 1, message);
        }
    }
}

void checkGatedClocks(AnalysisResult& result, const core::SourceFile& source,
                      const std::vector<parser::HdlToken>& tokens) {
    const std::set<std::string_view> gatingOperators{
        "&&", "||", "?", "&", "|", "^", "^~", "~^"
    };
    for (const auto& unit : result.structure) {
        if (unit.kind != parser::DesignUnitKind::VerilogModule ||
            unit.location.file.lexically_normal() != source.path().lexically_normal()) continue;
        std::set<std::string> clocks;
        for (const auto& clock : unit.clocks) clocks.insert(clock.signal);
        if (clocks.empty()) continue;

        std::size_t module = tokens.size();
        for (std::size_t i = 0; i + 1 < tokens.size(); ++i) {
            if (tokens[i].text == "module" && tokens[i + 1].text == unit.name &&
                tokens[i + 1].line == unit.location.line) {
                module = i;
                break;
            }
        }
        if (module == tokens.size()) continue;
        auto moduleEnd = module + 2;
        while (moduleEnd < tokens.size() && tokens[moduleEnd].text != "endmodule") ++moduleEnd;

        std::set<std::size_t> reported;
        const auto reportAssignment = [&](std::size_t begin, std::size_t op,
                                          std::size_t rhsEnd) {
            const auto target = simpleAssignmentTarget(tokens, begin, op);
            if (!target || !clocks.contains(tokens[*target].text)) return;
            bool gated = false;
            for (auto rhs = op + 1; rhs < rhsEnd; ++rhs) {
                if (gatingOperators.contains(tokens[rhs].text)) {
                    gated = true;
                    break;
                }
            }
            const auto& token = tokens[*target];
            if (!gated || !reported.insert(begin).second) return;
            emit(result, "GJB10157.6.1.6", source, token.line, 1,
                 "避免使用时钟门控.");
        };

        auto segment = module + 2;
        int round = 0, square = 0, brace = 0;
        for (auto index = module + 2; index < moduleEnd; ++index) {
            const auto& text = tokens[index].text;
            if (text == "(") ++round;
            else if (text == ")") --round;
            else if (text == "[") ++square;
            else if (text == "]") --square;
            else if (text == "{") ++brace;
            else if (text == "}") --brace;
            if (text != ";" || round != 0 || square != 0 || brace != 0) continue;

            std::size_t op = index;
            int localRound = 0, localSquare = 0, localBrace = 0;
            for (auto cursor = segment; cursor < index; ++cursor) {
                const auto& candidate = tokens[cursor].text;
                if (candidate == "(") ++localRound;
                else if (candidate == ")") --localRound;
                else if (candidate == "[") ++localSquare;
                else if (candidate == "]") --localSquare;
                else if (candidate == "{") ++localBrace;
                else if (candidate == "}") --localBrace;
                else if (localRound == 0 && localSquare == 0 && localBrace == 0 &&
                         (candidate == "=" || candidate == "<=")) {
                    op = cursor;
                    break;
                }
            }
            if (op != index) reportAssignment(segment, op, index);
            segment = index + 1;
        }
    }
}

void checkMultipleClockDomains(AnalysisResult& result, const core::SourceFile& source,
                               const std::vector<parser::HdlToken>& tokens,
                               const AnalysisOptions& options) {
    for (const auto& unit : result.structure) {
        if (unit.kind != parser::DesignUnitKind::VerilogModule ||
            unit.location.file.lexically_normal() != source.path().lexically_normal()) continue;
        if (options.topModule && !selectedTop(unit, options)) continue;

        std::size_t module = tokens.size();
        for (std::size_t i = 0; i + 1 < tokens.size(); ++i) {
            if (tokens[i].text == "module" && tokens[i + 1].text == unit.name &&
                tokens[i + 1].line == unit.location.line) {
                module = i;
                break;
            }
        }
        if (module == tokens.size()) continue;
        auto moduleEnd = module + 2;
        while (moduleEnd < tokens.size() && tokens[moduleEnd].text != "endmodule") ++moduleEnd;

        std::map<std::string, std::string> aliases;
        for (auto index = module + 2; index + 4 < moduleEnd; ++index) {
            if (tokens[index].text != "assign" ||
                tokens[index + 1].kind != parser::HdlTokenKind::Identifier ||
                tokens[index + 2].text != "=") continue;
            auto rhs = index + 3;
            if (rhs < moduleEnd && tokens[rhs].text == "~") ++rhs;
            if (rhs + 1 >= moduleEnd ||
                tokens[rhs].kind != parser::HdlTokenKind::Identifier ||
                tokens[rhs + 1].text != ";") continue;
            aliases[tokens[index + 1].text] = tokens[rhs].text;
            index = rhs + 1;
        }

        const auto canonical = [&](const std::string& signal) {
            std::string root = signal;
            std::set<std::string> visited;
            while (visited.insert(root).second) {
                const auto alias = aliases.find(root);
                if (alias == aliases.end()) break;
                root = alias->second;
            }
            return root;
        };

        std::set<std::string> domains;
        for (const auto& clock : unit.clocks) {
            const auto domain = canonical(clock.signal);
            if (!domains.insert(domain).second || domains.size() == 1) continue;
            emit(result, "GJB10157.6.1.7", source,
                 unit.location.line, 1, "建议仅使用一个时钟域");
            break;
        }
    }
}

void checkMixedAsynchronousSetReset(AnalysisResult& result,
                                    const core::SourceFile& source,
                                    const std::vector<parser::HdlToken>& tokens) {
    const auto constantClass = [](std::string text) -> std::optional<unsigned> {
        text = lower(std::move(text));
        text.erase(std::remove(text.begin(), text.end(), '_'), text.end());
        if (text == "'0") return 0U;
        if (text == "'1") return 1U;
        auto digits = std::string_view{text};
        unsigned base = 10;
        if (const auto quote = text.find('\''); quote != std::string::npos) {
            auto at = quote + 1;
            if (at < text.size() && text[at] == 's') ++at;
            if (at >= text.size()) return std::nullopt;
            switch (text[at++]) {
            case 'b': base = 2; break;
            case 'o': base = 8; break;
            case 'd': base = 10; break;
            case 'h': base = 16; break;
            default: return std::nullopt;
            }
            digits = std::string_view{text}.substr(at);
        }
        if (digits.empty()) return std::nullopt;
        unsigned value = 0;
        for (const char digit : digits) {
            unsigned decoded = 0;
            if (digit >= '0' && digit <= '9') decoded = static_cast<unsigned>(digit - '0');
            else if (digit >= 'a' && digit <= 'f')
                decoded = 10U + static_cast<unsigned>(digit - 'a');
            else return std::nullopt;
            if (decoded >= base) return std::nullopt;
            if (value > 1U || decoded > 1U) return 2U;
            value = value * base + decoded;
            if (value > 1U) return 2U;
        }
        return value;
    };

    for (std::size_t index = 0; index + 2 < tokens.size(); ++index) {
        if ((tokens[index].text != "always" && tokens[index].text != "always_ff") ||
            tokens[index + 1].text != "@" ||
            tokens[index + 2].text != "(") continue;
        const auto sensitivityEnd = closeParen(tokens, index + 2);
        if (sensitivityEnd == tokens.size()) continue;
        std::set<std::string> events;
        for (auto at = index + 3; at + 1 < sensitivityEnd; ++at) {
            if ((tokens[at].text == "posedge" || tokens[at].text == "negedge") &&
                tokens[at + 1].kind == parser::HdlTokenKind::Identifier)
                events.insert(tokens[at + 1].text);
        }
        if (events.size() < 3 || sensitivityEnd + 1 >= tokens.size()) continue;
        const auto bodyBegin = sensitivityEnd + 1;
        const auto bodyEnd = statementEnd(tokens, bodyBegin);
        if (bodyEnd <= bodyBegin || bodyEnd > tokens.size()) continue;

        bool reported = false;
        for (auto root = bodyBegin; root < bodyEnd && !reported; ++root) {
            if (tokens[root].text != "if" || root + 1 >= bodyEnd ||
                tokens[root + 1].text != "(") continue;
            const auto treeEnd = statementEnd(tokens, root);
            if (treeEnd <= root || treeEnd > bodyEnd) continue;

            std::size_t matchingEventOccurrences = 0;
            std::set<std::string> conditionEvents;
            std::vector<std::pair<std::size_t, std::size_t>> conditions;
            for (auto nested = root; nested < treeEnd; ++nested) {
                if (tokens[nested].text != "if" || nested + 1 >= treeEnd ||
                    tokens[nested + 1].text != "(") continue;
                const auto conditionEnd = closeParen(tokens, nested + 1);
                if (conditionEnd >= treeEnd) break;
                conditions.emplace_back(nested + 1, conditionEnd);
                for (auto condition = nested + 2; condition < conditionEnd; ++condition) {
                    if (tokens[condition].kind != parser::HdlTokenKind::Identifier ||
                        !events.contains(tokens[condition].text)) continue;
                    ++matchingEventOccurrences;
                    conditionEvents.insert(tokens[condition].text);
                }
                nested = conditionEnd;
            }
            if (matchingEventOccurrences <= 1 || conditionEvents.size() >= events.size()) {
                root = treeEnd - 1;
                continue;
            }

            bool hasZero = false;
            bool hasOne = false;
            const auto inCondition = [&](std::size_t token) {
                return std::ranges::any_of(conditions, [&](const auto& range) {
                    return range.first <= token && token <= range.second;
                });
            };
            for (auto token = root; token + 2 < treeEnd; ++token) {
                if ((tokens[token].text != "=" && tokens[token].text != "<=") ||
                    inCondition(token) || tokens[token + 1].kind != parser::HdlTokenKind::Number ||
                    tokens[token + 2].text != ";") continue;
                const auto value = constantClass(tokens[token + 1].text);
                if (!value) continue;
                hasZero = hasZero || *value == 0U || *value > 1U;
                hasOne = hasOne || *value == 1U || *value > 1U;
            }
            if (hasZero && hasOne) {
                emit(result, "GJB10157.6.2.9", source,
                     tokens[root].line, 1,
                     "always中同时使用了异步复位信号和异步置位信号");
                reported = true;
            }
            root = treeEnd - 1;
        }
        index = bodyEnd - 1;
    }
}

void checkAlwaysIfElseNative(AnalysisResult& result, const core::SourceFile& source,
                             const std::vector<parser::HdlToken>& tokens) {
    struct SubroutineRange {
        std::size_t begin{};
        std::size_t end{};
    };
    std::map<std::string, SubroutineRange> subroutines;
    for (std::size_t index = 0; index < tokens.size(); ++index) {
        const auto& keyword = tokens[index].text;
        if (keyword != "task" && keyword != "function") continue;
        const auto terminator = keyword == "task" ? "endtask" : "endfunction";
        auto finish = index + 1;
        while (finish < tokens.size() && tokens[finish].text != terminator) ++finish;
        if (finish == tokens.size()) continue;
        auto headerEnd = index + 1;
        while (headerEnd < finish && tokens[headerEnd].text != ";") ++headerEnd;
        if (headerEnd == finish) {
            index = finish;
            continue;
        }
        auto nameLimit = index + 1;
        while (nameLimit < headerEnd && tokens[nameLimit].text != "(") ++nameLimit;
        std::size_t nameIndex = tokens.size();
        for (auto candidate = index + 1; candidate < nameLimit; ++candidate) {
            if (tokens[candidate].kind == parser::HdlTokenKind::Identifier)
                nameIndex = candidate;
        }
        if (nameIndex != tokens.size())
            subroutines.emplace(tokens[nameIndex].text,
                                SubroutineRange{headerEnd + 1, finish});
        index = finish;
    }

    const auto checkIfRange = [&](std::size_t begin, std::size_t end) {
        for (auto index = begin; index < end; ++index) {
            if (tokens[index].text != "if" || index + 1 >= end ||
                tokens[index + 1].text != "(") continue;
            const auto close = closeParen(tokens, index + 1);
            if (close >= end || close + 1 >= end) continue;
            const auto thenEnd = statementEnd(tokens, close + 1);
            if (thenEnd > end) continue;
            if (thenEnd == end || tokens[thenEnd].text != "else")
                emit(result, "GJB10157.9.2.11", source,
                     tokens[index].line, tokens[index].column,
                     "always 过程中的 if 分支缺少 else 分支");
        }
    };

    std::set<std::string> expandedSubroutines;
    for (std::size_t index = 0; index < tokens.size(); ++index) {
        const auto& word = tokens[index].text;
        if (word != "always" && word != "always_comb" &&
            word != "always_latch" && word != "always_ff") continue;
        bool combinational = true;
        auto body = index + 1;
        if (body < tokens.size() && tokens[body].text == "@") {
            ++body;
            if (body >= tokens.size()) continue;
            if (tokens[body].text == "*") {
                ++body;
            } else if (tokens[body].text == "(") {
                const auto close = closeParen(tokens, body);
                if (close == tokens.size()) continue;
                for (auto event = body + 1; event < close; ++event) {
                    if (tokens[event].text == "posedge" ||
                        tokens[event].text == "negedge") {
                        combinational = false;
                        break;
                    }
                }
                body = close + 1;
            } else if (tokens[body].kind == parser::HdlTokenKind::Identifier) {
                // A named event is an immediate AST_EDGE rather than one of
                // the two rejected edge types, so advance to its statement.
                ++body;
            }
        }
        if (!combinational || body >= tokens.size()) continue;
        const auto end = statementEnd(tokens, body);
        if (end <= body || end > tokens.size()) continue;
        checkIfRange(body, end);

        // The native run discovers calls from the AST_ALWAYS subtree first,
        // then scans the directly referenced definitions. It does not repeat
        // call discovery inside those definitions, so this adapter deliberately
        // performs one expansion level and de-duplicates each named definition.
        for (auto call = body; call < end; ++call) {
            const auto found = subroutines.find(tokens[call].text);
            if (found == subroutines.end() || call + 1 >= end) continue;
            if (tokens[call + 1].text != "(" && tokens[call + 1].text != ";") continue;
            if (!expandedSubroutines.insert(found->first).second) continue;
            checkIfRange(found->second.begin, found->second.end);
        }
        index = end - 1;
    }
}

void checkDefinitelyEmptyVerilogFor(AnalysisResult& result, const core::SourceFile& source,
                                    const std::vector<parser::HdlToken>& tokens) {
    const auto literal = [](std::string value) -> std::optional<std::int64_t> {
        value.erase(std::remove(value.begin(), value.end(), '_'), value.end());
        if (value.empty()) return std::nullopt;
        int base = 10;
        auto digits = value;
        if (const auto quote = value.find('\''); quote != std::string::npos) {
            auto marker = quote + 1;
            if (marker < value.size() && (value[marker] == 's' || value[marker] == 'S')) ++marker;
            if (marker >= value.size()) return std::nullopt;
            switch (static_cast<char>(std::tolower(static_cast<unsigned char>(value[marker])))) {
            case 'b': base = 2; break;
            case 'o': base = 8; break;
            case 'd': base = 10; break;
            case 'h': base = 16; break;
            default: return std::nullopt;
            }
            digits = value.substr(marker + 1);
        }
        if (digits.empty() || digits.find_first_of("xXzZ?") != std::string::npos)
            return std::nullopt;
        bool negative = false;
        if (digits.front() == '+' || digits.front() == '-') {
            negative = digits.front() == '-';
            digits.erase(digits.begin());
        }
        if (digits.empty()) return std::nullopt;
        std::uint64_t parsed = 0;
        const auto [end, error] = std::from_chars(
            digits.data(), digits.data() + digits.size(), parsed, base);
        if (error != std::errc{} || end != digits.data() + digits.size() ||
            parsed > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
            return std::nullopt;
        return negative ? -static_cast<std::int64_t>(parsed) : static_cast<std::int64_t>(parsed);
    };

    std::map<std::string, std::int64_t> constants;
    // The conditional preprocessor intentionally blanks directive lines, so
    // recover only single-line, object-like numeric defines from the original
    // source. Function-like and expression macros remain unproved.
    std::istringstream sourceLines(stripRtlCommentsPreservingLines(source.content(), false));
    for (std::string line; std::getline(sourceLines, line);) {
        const auto first = line.find_first_not_of(" \t\r");
        if (first == std::string::npos || line.compare(first, 7, "`define") != 0) continue;
        std::istringstream definition(line.substr(first + 7));
        std::string name, value, extra;
        if ((definition >> name >> value) && !(definition >> extra))
            if (const auto parsed = literal(value)) constants[name] = *parsed;
    }
    const auto checkedBinary = [](std::string_view op, std::int64_t left,
                                  std::int64_t right) -> std::optional<std::int64_t> {
        const auto checkedAdd = [](std::int64_t lhs, std::int64_t rhs)
                -> std::optional<std::int64_t> {
            if ((rhs > 0 && lhs > std::numeric_limits<std::int64_t>::max() - rhs) ||
                (rhs < 0 && lhs < std::numeric_limits<std::int64_t>::min() - rhs)) {
                return std::nullopt;
            }
            return lhs + rhs;
        };
        const auto checkedSubtract = [](std::int64_t lhs, std::int64_t rhs)
                -> std::optional<std::int64_t> {
            if ((rhs < 0 && lhs > std::numeric_limits<std::int64_t>::max() + rhs) ||
                (rhs > 0 && lhs < std::numeric_limits<std::int64_t>::min() + rhs)) {
                return std::nullopt;
            }
            return lhs - rhs;
        };
        const auto checkedMultiply = [](std::int64_t lhs, std::int64_t rhs)
                -> std::optional<std::int64_t> {
            const auto magnitude = [](std::int64_t value) -> std::uint64_t {
                return value >= 0 ? static_cast<std::uint64_t>(value)
                                  : static_cast<std::uint64_t>(-(value + 1)) + 1;
            };
            const bool negative = (lhs < 0) != (rhs < 0);
            const auto lhsMagnitude = magnitude(lhs);
            const auto rhsMagnitude = magnitude(rhs);
            const auto maximumMagnitude = negative
                ? static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + 1
                : static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
            if (lhsMagnitude != 0 && rhsMagnitude > maximumMagnitude / lhsMagnitude) {
                return std::nullopt;
            }
            const auto product = lhsMagnitude * rhsMagnitude;
            if (!negative) return static_cast<std::int64_t>(product);
            if (product == maximumMagnitude) return std::numeric_limits<std::int64_t>::min();
            return -static_cast<std::int64_t>(product);
        };
        if (op == "+") return checkedAdd(left, right);
        if (op == "-") return checkedSubtract(left, right);
        if (op == "*") return checkedMultiply(left, right);
        if (op == "/") {
            if (right == 0 || (left == std::numeric_limits<std::int64_t>::min() && right == -1))
                return std::nullopt;
            return left / right;
        }
        if (op == "%") {
            if (right == 0 || (left == std::numeric_limits<std::int64_t>::min() && right == -1))
                return std::nullopt;
            return left % right;
        }
        if (op == "<<") {
            if (right < 0 || right > 62 || left < 0) return std::nullopt;
            if (left > (std::numeric_limits<std::int64_t>::max() >> right)) {
                return std::nullopt;
            }
            return left << right;
        }
        if (op == ">>") {
            if (right < 0 || right > 62 || left < 0) return std::nullopt;
            return left >> right;
        }
        if (op == "<") return left < right;
        if (op == "<=") return left <= right;
        if (op == ">") return left > right;
        if (op == ">=") return left >= right;
        if (op == "==" || op == "===") return left == right;
        if (op == "!=" || op == "!==") return left != right;
        if (op == "&") return left & right;
        if (op == "^") return left ^ right;
        if (op == "~^") return ~(left ^ right);
        if (op == "|") return left | right;
        if (op == "&&") return left != 0 && right != 0;
        if (op == "||") return left != 0 || right != 0;
        return std::nullopt;
    };
    const auto precedence = [](std::string_view op) {
        if (op == "||") return 1;
        if (op == "&&") return 2;
        if (op == "|") return 3;
        if (op == "^" || op == "~^") return 4;
        if (op == "&") return 5;
        if (op == "==" || op == "!=" || op == "===" || op == "!==") return 6;
        if (op == "<" || op == "<=" || op == ">" || op == ">=") return 7;
        if (op == "<<" || op == ">>") return 8;
        if (op == "+" || op == "-") return 9;
        if (op == "*" || op == "/" || op == "%") return 10;
        return 0;
    };
    std::function<std::optional<std::int64_t>(std::size_t, std::size_t,
                                               const std::string&,
                                               std::optional<std::int64_t>)> evaluate;
    evaluate = [&](std::size_t begin, std::size_t end, const std::string& counter,
                   std::optional<std::int64_t> counterValue) -> std::optional<std::int64_t> {
        std::function<std::optional<std::int64_t>(std::size_t&, int)> expression;
        const auto primary = [&](auto&& self, std::size_t& position)
            -> std::optional<std::int64_t> {
            if (position >= end) return std::nullopt;
            const auto op = tokens[position].text;
            if (op == "+" || op == "-" || op == "!" || op == "~") {
                ++position;
                auto value = self(self, position);
                if (!value) return std::nullopt;
                if (op == "+") return value;
                if (op == "!") return *value == 0;
                if (op == "~") return ~*value;
                if (*value == std::numeric_limits<std::int64_t>::min()) return std::nullopt;
                return -*value;
            }
            if (op == "(") {
                ++position;
                auto value = expression(position, 1);
                if (!value || position >= end || tokens[position].text != ")")
                    return std::nullopt;
                ++position;
                return value;
            }
            if (tokens[position].kind == parser::HdlTokenKind::Number) {
                ++position;
                return literal(op);
            }
            if (tokens[position].kind == parser::HdlTokenKind::Identifier) {
                ++position;
                if (op == counter && counterValue) return counterValue;
                if (const auto found = constants.find(op); found != constants.end())
                    return found->second;
                return std::nullopt;
            }
            if (op == "`" && position + 1 < end &&
                tokens[position + 1].kind == parser::HdlTokenKind::Identifier) {
                const auto name = tokens[position + 1].text;
                position += 2;
                if (const auto found = constants.find(name); found != constants.end())
                    return found->second;
            }
            return std::nullopt;
        };
        expression = [&](std::size_t& position, int minimum)
            -> std::optional<std::int64_t> {
            auto left = primary(primary, position);
            if (!left) return std::nullopt;
            while (position < end) {
                const auto op = tokens[position].text;
                const auto level = precedence(op);
                if (level < minimum) break;
                ++position;
                auto right = expression(position, level + 1);
                if (!right) return std::nullopt;
                left = checkedBinary(op, *left, *right);
                if (!left) return std::nullopt;
            }
            return left;
        };
        auto position = begin;
        auto value = expression(position, 1);
        return value && position == end ? value : std::nullopt;
    };
    // Resolve direct numeric parameter defaults in source order. This matches
    // the recovered parser-time simplification used by the packaged rule
    // example; expression/default cycles and instance overrides stay unknown.
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        if (tokens[i].text != "parameter" && tokens[i].text != "localparam") continue;
        auto segment = i + 1;
        int brackets = 0;
        for (auto j = segment; j <= tokens.size(); ++j) {
            const bool atEnd = j == tokens.size();
            const auto text = atEnd ? std::string{} : tokens[j].text;
            const bool boundary = atEnd || (brackets == 0 &&
                (text == "," || text == ";" || text == ")"));
            if (boundary) {
                std::size_t equals = j, name = j;
                for (auto k = segment; k < j; ++k) {
                    if (tokens[k].text == "=") { equals = k; break; }
                    if (tokens[k].kind == parser::HdlTokenKind::Identifier &&
                        tokens[k].text != "signed" && tokens[k].text != "unsigned" &&
                        tokens[k].text != "integer" && tokens[k].text != "int" &&
                        tokens[k].text != "logic" && tokens[k].text != "reg" &&
                        tokens[k].text != "wire") name = k;
                }
                if (name < equals)
                    if (const auto value = evaluate(equals + 1, j, {}, std::nullopt))
                        constants[tokens[name].text] = *value;
                if (atEnd || text == ";" || text == ")") { i = j; break; }
                segment = j + 1;
            }
            if (!atEnd) {
                if (text == "[") ++brackets;
                else if (text == "]") --brackets;
            }
        }
    }
    for (std::size_t i = 0; i + 1 < tokens.size(); ++i) {
        if (tokens[i].text != "for" || tokens[i + 1].text != "(") continue;
        const auto close = closeParen(tokens, i + 1);
        if (close == tokens.size()) continue;
        std::array<std::size_t, 2> separators{tokens.size(), tokens.size()};
        std::size_t count = 0;
        int depth = 1;
        for (auto j = i + 2; j < close; ++j) {
            if (tokens[j].text == "(") ++depth;
            else if (tokens[j].text == ")") --depth;
            else if (tokens[j].text == ";" && depth == 1) {
                if (count < separators.size()) separators[count] = j;
                ++count;
            }
        }
        if (count != 2) continue;
        std::size_t initEquals = separators[0];
        for (auto j = i + 2; j < separators[0]; ++j)
            if (tokens[j].text == "=") { initEquals = j; break; }
        if (initEquals == separators[0] || initEquals == i + 2 ||
            tokens[initEquals - 1].kind != parser::HdlTokenKind::Identifier) continue;
        const auto counter = tokens[initEquals - 1].text;
        const auto initial = evaluate(initEquals + 1, separators[0], {}, std::nullopt);
        if (!initial) continue;
        const auto firstTest = evaluate(separators[0] + 1, separators[1], counter, initial);
        if (firstTest && *firstTest == 0)
            emit(result, "GJB10157.9.3.4", source, tokens[i].line, tokens[i].column,
                 "for 循环初始值不满足首次循环条件，循环体不会执行");
        i = close;
    }
}

void checkForBodyRuntimeArithmetic(AnalysisResult& result, const core::SourceFile& source,
                                   const std::vector<parser::HdlToken>& tokens) {
    const VerilogConstantExpressions declarations(tokens);

    struct OperatorInfo { int precedence; bool arithmetic; bool rightAssociative; };
    const auto operatorInfo = [](std::string_view text) -> std::optional<OperatorInfo> {
        if (text == "=") return OperatorInfo{0, false, false};
        if (text == "||") return OperatorInfo{1, false, false};
        if (text == "&&") return OperatorInfo{2, false, false};
        if (text == "|") return OperatorInfo{3, false, false};
        if (text == "^" || text == "^~" || text == "~^")
            return OperatorInfo{4, false, false};
        if (text == "&") return OperatorInfo{5, false, false};
        if (text == "==" || text == "!=" || text == "===" || text == "!==")
            return OperatorInfo{6, false, false};
        if (text == "<" || text == "<=" || text == ">" || text == ">=")
            return OperatorInfo{7, false, false};
        if (text == "<<" || text == ">>" || text == "<<<" || text == ">>>")
            return OperatorInfo{8, false, false};
        if (text == "+" || text == "-") return OperatorInfo{9, true, false};
        if (text == "*" || text == "/" || text == "%")
            return OperatorInfo{10, true, false};
        if (text == "**") return OperatorInfo{11, true, true};
        return std::nullopt;
    };
    const auto canEndOperand = [&](std::size_t index) {
        if (index >= tokens.size()) return false;
        return tokens[index].kind == parser::HdlTokenKind::Identifier ||
            tokens[index].kind == parser::HdlTokenKind::Number ||
            tokens[index].kind == parser::HdlTokenKind::String ||
            tokens[index].text == ")" || tokens[index].text == "]" ||
            tokens[index].text == "}";
    };

    for (std::size_t i = 0; i + 1 < tokens.size(); ++i) {
        if (tokens[i].text != "for" || tokens[i + 1].text != "(") continue;
        const auto close = closeParen(tokens, i + 1);
        if (close == tokens.size() || close + 1 >= tokens.size()) continue;
        auto firstSemicolon = i + 2;
        while (firstSemicolon < close && tokens[firstSemicolon].text != ";")
            ++firstSemicolon;
        if (firstSemicolon >= close) continue;
        std::size_t initEquals = firstSemicolon;
        for (auto cursor = i + 2; cursor < firstSemicolon; ++cursor)
            if (tokens[cursor].text == "=") { initEquals = cursor; break; }
        if (initEquals == firstSemicolon) continue;
        std::size_t counterToken = tokens.size();
        for (auto cursor = i + 2; cursor < initEquals; ++cursor)
            if (tokens[cursor].kind == parser::HdlTokenKind::Identifier &&
                tokens[cursor].text != "genvar" && tokens[cursor].text != "integer" &&
                tokens[cursor].text != "int" && tokens[cursor].text != "logic" &&
                tokens[cursor].text != "reg" && tokens[cursor].text != "bit" &&
                tokens[cursor].text != "signed" && tokens[cursor].text != "unsigned")
                counterToken = cursor;
        if (counterToken == tokens.size()) continue;
        const auto& counter = tokens[counterToken].text;
        const auto end = statementEnd(tokens, close + 1);
        if (end <= close + 1 || end > tokens.size()) continue;

        std::vector<bool> inNestedHeader(tokens.size(), false);
        for (auto cursor = close + 1; cursor + 1 < end; ++cursor) {
            if (tokens[cursor].text != "for" || tokens[cursor + 1].text != "(") continue;
            const auto nestedClose = closeParen(tokens, cursor + 1);
            if (nestedClose >= end) continue;
            for (auto header = cursor; header <= nestedClose; ++header)
                inNestedHeader[header] = true;
            cursor = nestedClose;
        }

        std::set<std::size_t> reportedIdentifiers;
        const auto collectExpression = [&](auto&& self, std::size_t begin,
                                           std::size_t expressionEnd) -> void {
            while (begin < expressionEnd &&
                   (tokens[begin].text == ";" || tokens[begin].text == "begin" ||
                    tokens[begin].text == "end")) ++begin;
            while (begin < expressionEnd && tokens[begin].text == "(" &&
                   closeParen(tokens, begin) + 1 == expressionEnd) {
                ++begin;
                --expressionEnd;
            }
            if (begin >= expressionEnd) return;

            int round = 0, square = 0, brace = 0;
            std::size_t segment = begin;
            bool split = false;
            for (auto cursor = begin; cursor < expressionEnd; ++cursor) {
                if (inNestedHeader[cursor]) continue;
                const auto& text = tokens[cursor].text;
                if (text == "(") ++round;
                else if (text == ")" && round > 0) --round;
                else if (text == "[") ++square;
                else if (text == "]" && square > 0) --square;
                else if (text == "{") ++brace;
                else if (text == "}" && brace > 0) --brace;
                else if (round == 0 && square == 0 && brace == 0 && text == ",") {
                    self(self, segment, cursor);
                    segment = cursor + 1;
                    split = true;
                }
            }
            if (split) {
                self(self, segment, expressionEnd);
                return;
            }

            std::optional<std::size_t> question;
            std::optional<std::size_t> colon;
            round = square = brace = 0;
            int ternaryDepth = 0;
            for (auto cursor = begin; cursor < expressionEnd; ++cursor) {
                if (inNestedHeader[cursor]) continue;
                const auto& text = tokens[cursor].text;
                if (text == "(") ++round;
                else if (text == ")" && round > 0) --round;
                else if (text == "[") ++square;
                else if (text == "]" && square > 0) --square;
                else if (text == "{") ++brace;
                else if (text == "}" && brace > 0) --brace;
                else if (round == 0 && square == 0 && brace == 0 && text == "?") {
                    if (ternaryDepth++ == 0) question = cursor;
                } else if (round == 0 && square == 0 && brace == 0 && text == ":" &&
                           ternaryDepth > 0 && --ternaryDepth == 0) {
                    colon = cursor;
                    break;
                }
            }
            if (question && colon) {
                self(self, begin, *question);
                self(self, *question + 1, *colon);
                self(self, *colon + 1, expressionEnd);
                return;
            }

            std::optional<std::size_t> root;
            std::optional<OperatorInfo> rootInfo;
            round = square = brace = 0;
            for (auto cursor = begin; cursor < expressionEnd; ++cursor) {
                if (inNestedHeader[cursor]) continue;
                const auto& text = tokens[cursor].text;
                if (text == "(") { ++round; continue; }
                if (text == ")") { if (round > 0) --round; continue; }
                if (text == "[") { ++square; continue; }
                if (text == "]") { if (square > 0) --square; continue; }
                if (text == "{") { ++brace; continue; }
                if (text == "}") { if (brace > 0) --brace; continue; }
                if (round != 0 || square != 0 || brace != 0) continue;
                const auto info = operatorInfo(text);
                if (!info || cursor == begin || cursor + 1 >= expressionEnd ||
                    ((text == "+" || text == "-") && !canEndOperand(cursor - 1))) continue;
                if (!rootInfo || info->precedence < rootInfo->precedence ||
                    (info->precedence == rootInfo->precedence && !info->rightAssociative)) {
                    root = cursor;
                    rootInfo = info;
                }
            }
            if (root && rootInfo) {
                if (rootInfo->arithmetic) {
                    for (auto cursor = begin; cursor < expressionEnd; ++cursor) {
                        if (inNestedHeader[cursor] || tokens[cursor].text == counter ||
                            !declarations.isDeclaredRuntimeIdentifier(cursor)) continue;
                        // AST_FCALL/AST_TCALL names are not AST_IDENTIFIER
                        // descendants; their argument identifiers are.
                        if (cursor + 1 < expressionEnd && tokens[cursor + 1].text == "(") continue;
                        reportedIdentifiers.insert(cursor);
                    }
                } else {
                    self(self, begin, *root);
                    self(self, *root + 1, expressionEnd);
                }
                return;
            }

            for (auto cursor = begin; cursor < expressionEnd; ++cursor) {
                if (inNestedHeader[cursor] ||
                    (tokens[cursor].text != "(" && tokens[cursor].text != "[" &&
                     tokens[cursor].text != "{")) continue;
                std::size_t nestedEnd = expressionEnd;
                if (tokens[cursor].text == "(") nestedEnd = closeParen(tokens, cursor);
                else {
                    const auto opener = tokens[cursor].text;
                    const auto closer = opener == "[" ? "]" : "}";
                    int depth = 1;
                    for (auto at = cursor + 1; at < expressionEnd; ++at) {
                        if (tokens[at].text == opener) ++depth;
                        else if (tokens[at].text == closer && --depth == 0) {
                            nestedEnd = at;
                            break;
                        }
                    }
                }
                if (nestedEnd >= expressionEnd) continue;
                self(self, cursor + 1, nestedEnd);
                cursor = nestedEnd;
            }
        };

        std::size_t segment = close + 1;
        for (auto cursor = segment; cursor <= end; ++cursor) {
            const bool boundary = cursor == end ||
                (cursor < end && tokens[cursor].text == ";" && !inNestedHeader[cursor]);
            if (!boundary) continue;
            collectExpression(collectExpression, segment, cursor);
            segment = cursor + 1;
        }
        for (const auto identifier : reportedIdentifiers)
            emit(result, "GJB10157.9.3.2", source,
                 tokens[identifier].line, tokens[identifier].column,
                 "for 循环体中的算术运算涉及循环变量 " + counter +
                     " 以外的运行时变量 " + tokens[identifier].text);
        i = end - 1;
    }
}

void checkForHeaderConsistency(AnalysisResult& result, const core::SourceFile& source,
                               const std::vector<parser::HdlToken>& tokens) {
    const VerilogConstantExpressions declarations(tokens);
    for (std::size_t i = 0; i + 1 < tokens.size(); ++i) {
        if (tokens[i].text != "for" || tokens[i + 1].text != "(") continue;
        const auto close = closeParen(tokens, i + 1);
        if (close == tokens.size()) continue;
        std::array<std::size_t, 2> separators{tokens.size(), tokens.size()};
        std::size_t count = 0;
        int depth = 1;
        for (auto j = i + 2; j < close; ++j) {
            if (tokens[j].text == "(") ++depth;
            else if (tokens[j].text == ")") --depth;
            else if (tokens[j].text == ";" && depth == 1) {
                if (count < separators.size()) separators[count] = j;
                ++count;
            }
        }
        if (count != 2) continue;
        const auto topLevelAssignment = [&](std::size_t begin, std::size_t end) {
            int round = 0, square = 0, brace = 0;
            for (auto at = begin; at < end; ++at) {
                const auto& text = tokens[at].text;
                if (text == "(") ++round;
                else if (text == ")") --round;
                else if (text == "[") ++square;
                else if (text == "]") --square;
                else if (text == "{") ++brace;
                else if (text == "}") --brace;
                else if (text == "=" && round == 0 && square == 0 && brace == 0)
                    return at;
            }
            return end;
        };
        const auto initEquals = topLevelAssignment(i + 2, separators[0]);
        const auto stepEquals = topLevelAssignment(separators[1] + 1, close);
        if (initEquals == separators[0] || stepEquals == close) continue;
        const auto assignmentTarget = [&](std::size_t begin, std::size_t equals) {
            for (auto at = begin; at < equals; ++at)
                if (tokens[at].kind == parser::HdlTokenKind::Identifier &&
                    tokens[at].text != "genvar" && tokens[at].text != "integer" &&
                    tokens[at].text != "int" && tokens[at].text != "logic" &&
                    tokens[at].text != "reg" && tokens[at].text != "bit" &&
                    tokens[at].text != "signed" && tokens[at].text != "unsigned")
                    return at;
            return tokens.size();
        };
        const auto counterToken = assignmentTarget(i + 2, initEquals);
        const auto stepTarget = assignmentTarget(separators[1] + 1, stepEquals);
        if (counterToken == tokens.size() || stepTarget == tokens.size() ||
            !declarations.isDeclaredRuntimeIdentifier(counterToken) ||
            !declarations.isDeclaredRuntimeIdentifier(stepTarget)) continue;
        const auto& counter = tokens[counterToken].text;
        if (declarations.hasRuntimeDependency(initEquals + 1, separators[0]))
            emit(result, "GJB10157.9.3.1", source, tokens[i].line, tokens[i].column,
                 "for 循环初值依赖运行时变量");
        if (declarations.hasRuntimeDependencyExcept(
                separators[0] + 1, separators[1], counter))
            emit(result, "GJB10157.9.3.1", source, tokens[i].line, tokens[i].column,
                 "for 循环条件依赖循环计数器以外的运行时变量");
        if (tokens[stepTarget].text != counter)
            emit(result, "GJB10157.9.3.1", source, tokens[i].line, tokens[i].column,
                 "for 循环步进写入的变量与初始计数器不一致");
        i = close;
    }
}

void checkResetBranchInsideFor(AnalysisResult& result, const core::SourceFile& source,
                               const std::vector<parser::HdlToken>& tokens) {
    if (std::ranges::count_if(tokens, [](const auto& token) {
            return token.text == "module";
        }) != 1)
        return;
    const auto blockStatements = [&](std::size_t statement,
                                     std::size_t limit) {
        std::vector<std::size_t> statements;
        if (statement >= limit || statement >= tokens.size()) return statements;
        if (tokens[statement].text != "begin") {
            statements.push_back(statement);
            return statements;
        }
        const auto blockEnd = statementEnd(tokens, statement);
        if (blockEnd == tokens.size() || blockEnd <= statement + 1) return statements;
        auto cursor = statement + 1;
        if (cursor + 1 < blockEnd && tokens[cursor].text == ":" &&
            tokens[cursor + 1].kind == parser::HdlTokenKind::Identifier)
            cursor += 2;
        const auto closingEnd = blockEnd - 1;
        while (cursor < closingEnd && cursor < limit) {
            if (tokens[cursor].text == ";") { ++cursor; continue; }
            statements.push_back(cursor);
            const auto next = statementEnd(tokens, cursor);
            if (next <= cursor || next > closingEnd) break;
            cursor = next;
        }
        return statements;
    };
    const auto unwrapFirstBlock = [&](std::size_t statement,
                                      std::size_t limit) {
        auto statements = blockStatements(statement, limit);
        if (!statements.empty() && tokens[statements.front()].text == "begin")
            statements = blockStatements(statements.front(), limit);
        return statements;
    };
    const auto completeIfElse = [&](auto&& self, std::size_t ifToken,
                                    std::size_t limit) -> bool {
        if (ifToken + 1 >= limit || tokens[ifToken].text != "if" ||
            tokens[ifToken + 1].text != "(") return false;
        const auto close = closeParen(tokens, ifToken + 1);
        if (close >= limit || close + 1 >= limit) return false;
        const auto thenEnd = statementEnd(tokens, close + 1);
        if (thenEnd >= limit || tokens[thenEnd].text != "else" ||
            thenEnd + 1 >= limit) return false;
        const auto elseBegin = thenEnd + 1;
        if (tokens[elseBegin].text == "if") return self(self, elseBegin, limit);
        const auto elseEnd = statementEnd(tokens, elseBegin);
        return elseEnd > elseBegin && elseEnd <= limit;
    };
    const auto directConditionIdentifier = [&](std::size_t ifToken,
                                               std::size_t limit)
        -> std::optional<std::size_t> {
        if (ifToken + 1 >= limit || tokens[ifToken + 1].text != "(")
            return std::nullopt;
        const auto close = closeParen(tokens, ifToken + 1);
        if (close >= limit) return std::nullopt;
        auto begin = ifToken + 2;
        auto end = close;
        while (begin < end && tokens[begin].text == "(" &&
               closeParen(tokens, begin) + 1 == end) {
            ++begin;
            --end;
        }
        if (begin < end && tokens[begin].text == "!") ++begin;
        return begin + 1 == end &&
               tokens[begin].kind == parser::HdlTokenKind::Identifier
            ? std::optional<std::size_t>{begin} : std::nullopt;
    };

    for (std::size_t process = 0; process + 3 < tokens.size(); ++process) {
        if ((tokens[process].text != "always" &&
             tokens[process].text != "always_ff") ||
            tokens[process + 1].text != "@" || tokens[process + 2].text != "(")
            continue;
        const auto eventEnd = closeParen(tokens, process + 2);
        if (eventEnd == tokens.size()) continue;
        std::set<std::string> eventNames;
        for (auto event = process + 3; event + 1 < eventEnd; ++event) {
            if (tokens[event].text != "posedge" && tokens[event].text != "negedge")
                continue;
            auto child = event + 1;
            auto childEnd = child + 1;
            while (child < eventEnd && tokens[child].text == "(") {
                const auto close = closeParen(tokens, child);
                if (close >= eventEnd) break;
                ++child;
                childEnd = close;
            }
            if (child < eventEnd && child + 1 == childEnd &&
                tokens[child].kind == parser::HdlTokenKind::Identifier)
                eventNames.insert(tokens[child].text);
        }
        if (eventNames.empty() || eventEnd + 1 >= tokens.size()) continue;
        const auto processEnd = statementEnd(tokens, eventEnd + 1);
        if (processEnd <= eventEnd + 1 || processEnd > tokens.size()) continue;
        auto processStatements = unwrapFirstBlock(eventEnd + 1, processEnd);
        for (const auto loop : processStatements) {
            if (loop + 1 >= processEnd || tokens[loop].text != "for" ||
                tokens[loop + 1].text != "(") continue;
            const auto headerEnd = closeParen(tokens, loop + 1);
            if (headerEnd >= processEnd || headerEnd + 1 >= processEnd) continue;
            const auto loopEnd = statementEnd(tokens, headerEnd + 1);
            if (loopEnd <= headerEnd + 1 || loopEnd > processEnd) continue;
            auto loopStatements = unwrapFirstBlock(headerEnd + 1, loopEnd);
            for (const auto statement : loopStatements) {
                if (tokens[statement].text != "if" ||
                    !completeIfElse(completeIfElse, statement, loopEnd)) continue;
                const auto condition = directConditionIdentifier(statement, loopEnd);
                if (!condition || !eventNames.contains(tokens[*condition].text)) continue;
                emit(result, "GJB10157.9.3.3", source,
                     tokens[loop].line, tokens[loop].column,
                     "for 循环中同时出现复位部分和逻辑部分");
            }
        }
        process = processEnd - 1;
    }
}

void expressionChecks(AnalysisResult& result, const core::SourceFile& source,
                      const std::vector<parser::HdlToken>& tokens, bool vhdl,
                      const parser::FrontendSourceView* sourceView) {
    const auto nativeLine=[&](std::size_t line) {
        return sourceView?sourceView->report(line,1).line:line;
    };
    std::vector<bool> condition(tokens.size(), false);
    const VerilogConstantExpressions constants(tokens);
    std::vector<char> constantCaseModes(tokens.size(),0);
    if(!vhdl) {
        std::vector<char> modes;
        for(std::size_t at=0;at<tokens.size();++at) {
            const auto& candidate=tokens[at];
            const bool keyword=candidate.kind==parser::HdlTokenKind::Identifier &&
                candidate.offset<source.content().size()&&source.content()[candidate.offset]!='\\';
            if(keyword&&(candidate.text=="case"||candidate.text=="casex"||candidate.text=="casez"))
                modes.push_back(candidate.text=="casex"?'x':candidate.text=="casez"?'z':0);
            constantCaseModes[at]=modes.empty()?0:modes.back();
            if(keyword&&candidate.text=="endcase"&&!modes.empty())modes.pop_back();
        }
    }
    // Decoder results are keyed by immutable parsed offsets, never mapped
    // display locations: distinct macro literals may share one report column.
    std::map<std::size_t,unsigned> encodedLiteralMasks;
    if(!vhdl)for(std::size_t at=0;at<tokens.size();++at) {
        if(tokens[at].kind!=parser::HdlTokenKind::Number)continue;
        const auto states=detail::nativeVerilogLiteralStates(tokens[at].text,constantCaseModes[at]);
        if(states&&*states)encodedLiteralMasks.emplace(tokens[at].offset,*states);
    }
    const auto encodedUnknownMask=[&](const parser::HdlToken& token) {
        const auto found=encodedLiteralMasks.find(token.offset);
        return found==encodedLiteralMasks.end()?0U:found->second;
    };
    if (!vhdl) {
        // Native 8.5: MODULE -> recursive ALWAYS/ASSIGN roots -> six binary
        // arithmetic types -> recursively inspect constant X/Z descendants.
        for (std::size_t i = 0; i < tokens.size(); ++i) {
            const auto& word = tokens[i].text;
            if (tokens[i].kind != parser::HdlTokenKind::Identifier ||
                source.content()[tokens[i].offset] == '\\') continue;
            if (word != "assign" && word != "always" && word != "always_comb" &&
                word != "always_ff" && word != "always_latch") continue;
            auto body = i + 1;
            if (word != "assign") {
                while (body < tokens.size() &&
                       (tokens[body].text == "@" || tokens[body].text == "#")) {
                    ++body;
                    if (body < tokens.size() && tokens[body].text == "(") {
                        const auto close = closeParen(tokens, body);
                        if (close == tokens.size()) { body = close; break; }
                        body = close + 1;
                    } else if (body < tokens.size()) ++body;
                }
            }
            if (body >= tokens.size()) continue;
            const auto end = statementEnd(tokens, body);
            for (const auto& occurrence : detail::unknownArithmeticOccurrences(
                     tokens, i + 1, end, encodedUnknownMask))
                emit(result, "GJB10157.8.5", source,
                     tokens[occurrence.operatorIndex].line,
                     tokens[occurrence.operatorIndex].column,
                     occurrence.state == 'x' ?
                         "算术表达式使用了包含 X 的值" :
                         "算术表达式使用了包含 Z 的值");
            i = end > i ? end - 1 : i;
        }
        const auto relationFilter = [&](std::size_t candidate) {
            if (tokens[candidate].text != "<=") return true;
            std::size_t statement = 0;
            for (std::size_t cursor = candidate; cursor > 0; --cursor) {
                const auto& previous = tokens[cursor - 1].text;
                if (previous == ";" || previous == "begin" || previous == "end") {
                    statement = cursor;
                    break;
                }
            }
            int parentheses = 0;
            int brackets = 0;
            int braces = 0;
            bool earlierAssignment = false;
            for (std::size_t cursor = statement; cursor < candidate; ++cursor) {
                const auto& text = tokens[cursor].text;
                if (text == "(") ++parentheses;
                else if (text == ")") --parentheses;
                else if (text == "[") ++brackets;
                else if (text == "]") --brackets;
                else if (text == "{") ++braces;
                else if (text == "}") --braces;
                else if (parentheses == 0 && brackets == 0 && braces == 0 &&
                         (text == "=" || text == "<=")) earlierAssignment = true;
            }
            // The first top-level <= after a direct procedural target is
            // AST_ASSIGN_LE. Nested <= and operators on an established RHS
            // remain AST_LE comparison nodes.
            return parentheses != 0 || brackets != 0 || braces != 0 || earlierAssignment;
        };
        for (const auto& occurrence : detail::unknownRelationOccurrences(
                 tokens, 0, tokens.size(), encodedUnknownMask, relationFilter)) {
            emit(result, "GJB10157.8.4", source,
                 tokens[occurrence.operatorIndex].line,
                 tokens[occurrence.operatorIndex].column,
                 occurrence.state == 'x' ?
                     "关系表达式使用了包含 X 的值" :
                     "关系表达式使用了包含 Z 的值");
        }
    }
    struct NativeDefaultCase {
        std::size_t start;
        std::size_t end;
        bool eligible;
        std::size_t moduleConstructorLine;
    };
    std::vector<NativeDefaultCase> nativeDefaultCases;
    std::vector<std::optional<std::size_t>> nativeModuleLines;
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        const auto& token = tokens[i];
        if (token.kind != parser::HdlTokenKind::Identifier ||
            source.content()[token.offset] == '\\') continue;
        const auto word = vhdl ? lower(token.text) : token.text;
        if (!vhdl && word == "endmodule") {
            if (!nativeModuleLines.empty()) nativeModuleLines.pop_back();
        } else if (!vhdl && word == "module") {
            auto name=i+1;
            if(name<tokens.size()&&(tokens[name].text=="automatic"||tokens[name].text=="static"))++name;
            nativeModuleLines.push_back(name<tokens.size()&&
                tokens[name].kind==parser::HdlTokenKind::Identifier
                ? std::optional<std::size_t>{nativeLine(tokens[name].line)} : std::nullopt);
        }
        while (!nativeDefaultCases.empty() && nativeDefaultCases.back().end <= i)
            nativeDefaultCases.pop_back();
        if (vhdl && (word == "if" || word == "elsif" || word == "when")) {
            for (auto j = i + 1; j < tokens.size(); ++j) {
                const auto next = lower(tokens[j].text);
                if (next == "then" || next == "else" || next == ";" || next == "=>") break;
                condition[j] = true;
            }
        }
        if (!vhdl && (word == "casex" || word == "casez") &&
            nativeWildcardCaseHasItem(tokens, i)) {
            emit(result, "GJB10157.9.2.8", source, token.line, token.column,
                 "避免使用 casex 或 casez 通配分支语句");
        }
        if (!vhdl && (word == "if" || word == "case" || word == "casex" || word == "casez") &&
            i + 1 < tokens.size() && tokens[i + 1].text == "(") {
            const auto end = closeParen(tokens, i + 1);
            if (end == tokens.size()) continue;
            if (word != "if") {
                const auto caseEnd = matchingNativeCaseEnd(tokens, i);
                if (caseEnd != tokens.size()) {
                    nativeDefaultCases.push_back(NativeDefaultCase{
                        i, caseEnd,
                        !nativeModuleLines.empty() && nativeModuleLines.back() &&
                        nativeLine(tokens[end].line) != *nativeModuleLines.back() &&
                        nativeCaseSelectorIsIdentifier(tokens, i),
                        nativeModuleLines.empty()?0:nativeModuleLines.back().value_or(0)});
                }
            }
            bool unknown = false;
            const bool constant = constants.isConstant(i + 2, end);
            for (auto j = i + 2; j < end; ++j) {
                condition[j] = true;
                unknown |= verilogUnknown(tokens[j]);
            }
            if (unknown && word != "casex" && word != "casez")
                emit(result, "GJB10157.9.2.4", source, token.line, token.column,
                              "if 条件或 case 控制表达式使用了 X 或 Z 状态");
            if (word != "if" && constant &&
                matchingNativeCaseEnd(tokens, i) != tokens.size())
                emit(result, "GJB10157.9.2.2", source, token.line, token.column,
                     "禁止在case语句的控制表达式中使用固定值.");
        }
        if (!vhdl && word == "default" && !nativeDefaultCases.empty() &&
            nativeDefaultCases.back().eligible &&
            nativeDirectCaseDefault(tokens, nativeDefaultCases.back().start, i)) {
            auto start = i + 1;
            if (start < tokens.size() && tokens[start].text == ":") ++start;
            const auto end = statementEnd(tokens, start);
            const auto assignments = detail::defaultAssignmentUnknowns(tokens, start, end,
                [](const auto& value) { return verilogUnknown(value, true); });
            for (const auto& assignment : assignments.assignments) {
                const bool eligibleUnknown=std::ranges::any_of(assignment.unknownLiteralIndices,
                    [&](std::size_t literal) {
                        return (encodedUnknownMask(tokens[literal])&1U)!=0&&
                            nativeLine(tokens[literal].endLine?tokens[literal].endLine:tokens[literal].line)!=
                            nativeDefaultCases.back().moduleConstructorLine;
                    });
                if (!eligibleUnknown) continue;
                const bool identifierRoot = assignment.lhsBegin < assignment.assignmentOperator &&
                    tokens[assignment.lhsBegin].kind == parser::HdlTokenKind::Identifier;
                auto rootNameEnd=assignment.lhsBegin;
                while(rootNameEnd<assignment.assignmentOperator&&tokens[rootNameEnd].text!="[")++rootNameEnd;
                const bool internalTarget = identifierRoot && std::ranges::any_of(
                    std::ranges::subrange(tokens.begin() + assignment.lhsBegin,
                                          tokens.begin() + rootNameEnd),
                    [](const auto& lhsToken) {
                        return lhsToken.kind == parser::HdlTokenKind::Identifier &&
                               lhsToken.text.find('$') != std::string::npos;
                    });
                if (internalTarget) continue;
                emit(result, "GJB10157.9.2.9", source, token.line, token.column,
                     "避免在default分支中出现包含'x'的值.");
            }
        }
    }

    if (vhdl) {
        const auto boundary = [&](std::size_t index) {
            const auto word = lower(tokens[index].text);
            return word == ";" || word == "," || word == ":" || word == "?" ||
                word == "begin" || word == "end" || word == "then" || word == "else" ||
                word == "when" || word == "if" || word == "elsif" || word == "return" ||
                word == "assert" || word == "report" || word == "and" || word == "or" ||
                word == "xor" || word == "nand" || word == "nor" || word == "xnor" ||
                word == ":=" || word == "=>" ||
                (word == "<=" && !condition[index]);
        };
        const auto lessEqualIsRelation = [&](std::size_t candidate) {
            if (condition[candidate]) return true;
            std::size_t statement = 0;
            for (std::size_t cursor = candidate; cursor > 0; --cursor) {
                const auto word = lower(tokens[cursor - 1].text);
                if (word == ";" || word == "begin" || word == "then" ||
                    word == "else" || word == "=>") {
                    statement = cursor;
                    break;
                }
            }
            int parentheses = 0;
            bool earlierAssignment = false;
            for (std::size_t cursor = statement; cursor < candidate; ++cursor) {
                const auto& text = tokens[cursor].text;
                if (text == "(") ++parentheses;
                else if (text == ")") --parentheses;
                else if (parentheses == 0 && (text == "<=" || text == ":="))
                    earlierAssignment = true;
            }
            return parentheses != 0 || earlierAssignment;
        };
        const auto directLiteral = [&](std::size_t begin, std::size_t end)
            -> std::optional<std::size_t> {
            while (begin < end && tokens[begin].text == "(" &&
                   closeParen(tokens, begin) == end - 1) {
                ++begin;
                --end;
            }
            if (begin + 1 == end && vhdlForbiddenComparisonValue(tokens[begin]))
                return begin;
            return std::nullopt;
        };
        for (std::size_t relation = 0; relation < tokens.size(); ++relation) {
            const auto& op = tokens[relation].text;
            if (op != "=" && op != "/=" && op != "<" && op != ">" &&
                op != ">=" && (op != "<=" || !lessEqualIsRelation(relation))) continue;

            std::size_t left = relation;
            int depth = 0;
            while (left > 0) {
                const auto index = left - 1;
                const auto& text = tokens[index].text;
                if (text == ")") ++depth;
                else if (text == "(") {
                    if (depth == 0) break;
                    --depth;
                }
                if (depth == 0 && boundary(index)) break;
                left = index;
            }
            std::size_t right = relation + 1;
            depth = 0;
            while (right < tokens.size()) {
                const auto& text = tokens[right].text;
                if (text == "(") ++depth;
                else if (text == ")") {
                    if (depth == 0) break;
                    --depth;
                }
                if (depth == 0 && boundary(right)) break;
                ++right;
            }
            for (const auto literal : {directLiteral(left, relation),
                                       directLiteral(relation + 1, right)}) {
                if (!literal) continue;
                emit(result, "GJB9765.4.4.c", source,
                     tokens[*literal].line, tokens[*literal].column,
                     "关系表达式使用了不可用于综合比较的逻辑状态值");
            }
        }
    }
}

bool startsWithHeaderComment(const std::vector<std::string>& lines, bool vhdl) {
    for (auto line : lines) {
        const auto first = line.find_first_not_of(" \t");
        if (first == std::string::npos) continue;
        const auto text = line.substr(first);
        return vhdl ? text.starts_with("--") :
                      (text.starts_with("//") || text.starts_with("/*"));
    }
    return false;
}

bool documentedHeader(const core::SourceFile& source,
                      const std::vector<parser::HdlToken>& tokens) {
    const auto header = lower(source.content().substr(0, tokens.empty() ?
        source.content().size() : tokens.front().offset));
    const auto field = [&](std::initializer_list<std::string_view> labels, bool valueRequired) {
        for (const auto label : labels) {
            const auto position = header.find(label);
            if (position == std::string::npos) continue;
            const auto colon = header.find(':', position + label.size());
            const auto newline = header.find('\n', position);
            if (colon == std::string::npos || (newline != std::string::npos && colon > newline)) continue;
            if (!valueRequired) return true;
            const auto value = header.find_first_not_of(" \t\r", colon + 1);
            if (value != std::string::npos && (newline == std::string::npos || value < newline) &&
                !header.substr(value).starts_with("//") && !header.substr(value).starts_with("--")) return true;
        }
        return false;
    };
    // The attachment's compact positive example 2 has an empty author field,
    // while detailed negative example 3 rejects one. This independent template
    // check distinguishes the forms; it is not the native keyword-map rule.
    const bool detailed = header.find("last modified") != std::string::npos ||
        header.find("last version") != std::string::npos;
    return field({"filename", "file name", "file", "文件名"}, true) &&
        field({"author", "作者", "修改人"}, detailed) &&
        field({"description", "功能描述", "说明"}, false) &&
        (!detailed || field({"history", "修改记录", "修改历史"}, false));
}


} // namespace fpga::analysis::eval_internal
