#include "analysis/standard_evaluator_internal.h"
#include "analysis/verilog_reset_loop_coverage.h"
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
#include "analysis/verilog_power_initialization.h"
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
        if (!hasLogic &&
            !detail::verilogContinuousAssignments(tokens, module + 2, moduleEnd, source.content()).empty()) {
            hasLogic = true;
        }
        static const std::set<std::string> gatePrimitives{
            "and", "nand", "or", "nor", "xor", "xnor", "not", "buf",
            "bufif0", "bufif1", "notif0", "notif1"
        };
        unsigned subprogramDepth = 0;
        for (auto index = module + 2; index < moduleEnd && !hasLogic; ++index) {
            if (tokens[index].text == "task" || tokens[index].text == "function")
                ++subprogramDepth;
            else if ((tokens[index].text == "endtask" ||
                      tokens[index].text == "endfunction") && subprogramDepth != 0)
                --subprogramDepth;
            if (subprogramDepth == 0 && tokens[index].text == "initial")
                hasLogic = true;
            if (subprogramDepth == 0 &&
                tokens[index].kind == parser::HdlTokenKind::Identifier &&
                gatePrimitives.contains(tokens[index].text))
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

namespace {

bool isSvKeywordNotIdent(std::string_view w) {
    static const std::set<std::string_view> kws{
        "module", "endmodule", "macromodule", "package", "endpackage",
        "function", "endfunction", "task", "endtask", "class", "endclass",
        "interface", "endinterface", "program", "endprogram", "struct", "union",
        "enum", "typedef", "packed", "signed", "unsigned", "input", "output",
        "inout", "ref", "wire", "reg", "logic", "bit", "byte", "shortint",
        "int", "longint", "integer", "real", "shortreal", "realtime", "time",
        "string", "void", "chandle", "event", "tri", "tri0", "tri1", "wand",
        "wor", "uwire", "supply0", "supply1", "parameter", "localparam", "var",
        "const", "static", "automatic", "genvar", "import", "export", "begin",
        "end", "if", "else", "case", "casex", "casez", "endcase", "default",
        "for", "while", "repeat", "forever", "do", "always", "always_ff",
        "always_comb", "always_latch", "initial", "final", "assign", "generate",
        "endgenerate", "posedge", "negedge", "edge", "or", "and", "not", "return",
        "type"
    };
    return kws.contains(w);
}

bool isSvDataTypeDeclKeyword(std::string_view w) {
    static const std::set<std::string_view> kws{
        "wire", "reg", "logic", "bit", "byte", "shortint", "int", "longint",
        "integer", "real", "shortreal", "realtime", "time", "string", "tri",
        "tri0", "tri1", "wand", "wor", "uwire", "supply0", "supply1", "var"
    };
    return kws.contains(w);
}

std::size_t findMatchingDelimiterToken(const std::vector<parser::HdlToken>& tokens,
                                       std::size_t openPos, std::size_t limit,
                                       std::string_view openTok, std::string_view closeTok) {
    if (openPos >= limit || tokens[openPos].text != openTok) return limit;
    int depth = 0;
    for (std::size_t k = openPos; k < limit; ++k) {
        if (tokens[k].text == openTok) ++depth;
        else if (tokens[k].text == closeTok && --depth == 0) return k;
    }
    return limit;
}

void collectEnumEnumerators(const std::vector<parser::HdlToken>& tokens,
                            std::size_t openBrace, std::size_t closeBrace,
                            std::map<std::string, SvSymbolKind>& out) {
    int paren = 0, brack = 0;
    bool expectName = true;
    for (std::size_t e = openBrace + 1; e < closeBrace; ++e) {
        const auto& et = tokens[e].text;
        if (et == "(") { ++paren; continue; }
        if (et == ")" && paren > 0) { --paren; continue; }
        if (et == "[") { ++brack; continue; }
        if (et == "]" && brack > 0) { --brack; continue; }
        if (paren == 0 && brack == 0 && et == ",") { expectName = true; continue; }
        if (paren == 0 && brack == 0 && et == "=") { expectName = false; continue; }
        if (expectName && paren == 0 && brack == 0 &&
            tokens[e].kind == parser::HdlTokenKind::Identifier && !isSvKeywordNotIdent(et)) {
            out[et] = SvSymbolKind::Constant;
            expectName = false;
        }
    }
}

void collectDeclaratorsInStatement(const std::vector<parser::HdlToken>& tokens,
                                   std::size_t begin, std::size_t semi,
                                   SvSymbolKind kind,
                                   std::map<std::string, SvSymbolKind>& out) {
    // Parse comma-separated declarators `name [dim] [= init], name2 [= init]`
    // Skip leading type/qualifiers/packed-dimensions until the declarator identifier before `=`, `,`, `[`, or `;`.
    int p = 0, b = 0, br = 0;
    std::size_t segStart = begin;
    auto processSeg = [&](std::size_t sBegin, std::size_t sEnd) {
        if (sBegin >= sEnd) return;
        // Find top-level `=` (initializer)
        std::size_t eqPos = sEnd;
        int dp = 0, db = 0, dbr = 0;
        for (std::size_t k = sBegin; k < sEnd; ++k) {
            const auto& t = tokens[k].text;
            if (t == "(") ++dp;
            else if (t == ")" && dp > 0) --dp;
            else if (t == "[") ++db;
            else if (t == "]" && db > 0) --db;
            else if (t == "{") ++dbr;
            else if (t == "}" && dbr > 0) --dbr;
            else if (dp == 0 && db == 0 && dbr == 0 && t == "=") { eqPos = k; break; }
        }
        // The declarator identifier is the last identifier at depth 0 before `eqPos` (skipping unpacked `[...]`)
        std::size_t scanEnd = eqPos;
        while (scanEnd > sBegin && tokens[scanEnd - 1].text == "]") {
            int d = 0;
            std::size_t k = scanEnd;
            while (k > sBegin) {
                --k;
                if (tokens[k].text == "]") ++d;
                else if (tokens[k].text == "[" && --d == 0) { scanEnd = k; break; }
            }
            if (d != 0) break;
        }
        if (scanEnd > sBegin && tokens[scanEnd - 1].kind == parser::HdlTokenKind::Identifier &&
            !isSvKeywordNotIdent(tokens[scanEnd - 1].text)) {
            out[tokens[scanEnd - 1].text] = kind;
        }
    };
    for (std::size_t k = begin; k <= semi; ++k) {
        if (k < semi) {
            const auto& t = tokens[k].text;
            if (t == "(") { ++p; continue; }
            if (t == ")" && p > 0) { --p; continue; }
            if (t == "[") { ++b; continue; }
            if (t == "]" && b > 0) { --b; continue; }
            if (t == "{") { ++br; continue; }
            if (t == "}" && br > 0) { --br; continue; }
            if (!(p == 0 && b == 0 && br == 0 && t == ",")) continue;
        }
        processSeg(segStart, k);
        segStart = k + 1;
    }
}

void scanSvDeclarativeRegion(const std::vector<parser::HdlToken>& tokens,
                             std::size_t begin, std::size_t end,
                             std::map<std::string, SvSymbolKind>& symbols,
                             std::vector<std::string>* wildcardImports = nullptr,
                             std::map<std::string, std::string>* explicitImports = nullptr,
                             bool skipModuleAndPackageBlocks = false) {
    for (std::size_t k = begin; k < end; ++k) {
        const auto& w = tokens[k].text;
        if (skipModuleAndPackageBlocks &&
            (w == "module" || w == "macromodule" || w == "package" || w == "interface")) {
            const std::string endKw = (w == "package") ? "endpackage"
                                    : (w == "interface") ? "endinterface" : "endmodule";
            while (k < end && tokens[k].text != endKw) ++k;
            continue;
        }
        if (w == "function" || w == "task" || w == "class" || w == "property" || w == "sequence") {
            // Record function/task name as NonConstant before skipping its body
            if ((w == "function" || w == "task") && k + 1 < end) {
                std::size_t fcur = k + 1;
                while (fcur < end && tokens[fcur].text != "(" && tokens[fcur].text != ";") ++fcur;
                if (fcur > k + 1 && tokens[fcur - 1].kind == parser::HdlTokenKind::Identifier &&
                    !isSvKeywordNotIdent(tokens[fcur - 1].text)) {
                    symbols[tokens[fcur - 1].text] = SvSymbolKind::NonConstant;
                }
            }
            const std::string endKw = (w == "function") ? "endfunction"
                                    : (w == "task") ? "endtask"
                                    : (w == "class") ? "endclass"
                                    : (w == "property") ? "endproperty" : "endsequence";
            while (k < end && tokens[k].text != endKw) ++k;
            continue;
        }
        if (w == "import") {
            std::size_t cur = k + 1;
            while (cur < end && tokens[cur].text != ";") {
                if (cur + 2 < end && tokens[cur].kind == parser::HdlTokenKind::Identifier &&
                    tokens[cur + 1].text == "::") {
                    const std::string pkg = tokens[cur].text;
                    const std::string item = tokens[cur + 2].text;
                    if (item == "*") {
                        if (wildcardImports) wildcardImports->push_back(pkg);
                    } else if (tokens[cur + 2].kind == parser::HdlTokenKind::Identifier) {
                        if (explicitImports) (*explicitImports)[item] = pkg;
                    }
                    cur += 3;
                    continue;
                }
                ++cur;
            }
            k = cur;
            continue;
        }
        if (w == "typedef") {
            std::size_t cur = k + 1;
            if (cur < end && tokens[cur].text == "enum") {
                while (cur < end && tokens[cur].text != "{" && tokens[cur].text != ";") ++cur;
                if (cur < end && tokens[cur].text == "{") {
                    const auto closeB = findMatchingDelimiterToken(tokens, cur, end, "{", "}");
                    if (closeB < end) {
                        collectEnumEnumerators(tokens, cur, closeB, symbols);
                        cur = closeB + 1;
                    }
                }
            }
            while (cur < end && tokens[cur].text != ";") {
                if (tokens[cur].text == "{") {
                    const auto cb = findMatchingDelimiterToken(tokens, cur, end, "{", "}");
                    cur = (cb < end) ? cb + 1 : end;
                } else {
                    ++cur;
                }
            }
            k = cur;
            continue;
        }
        if (w == "enum") {
            std::size_t cur = k + 1;
            while (cur < end && tokens[cur].text != "{" && tokens[cur].text != ";") ++cur;
            if (cur < end && tokens[cur].text == "{") {
                const auto closeB = findMatchingDelimiterToken(tokens, cur, end, "{", "}");
                if (closeB < end) {
                    collectEnumEnumerators(tokens, cur, closeB, symbols);
                    std::size_t semi = closeB + 1;
                    while (semi < end && tokens[semi].text != ";") ++semi;
                    if (closeB + 1 < semi) {
                        collectDeclaratorsInStatement(tokens, closeB + 1, semi, SvSymbolKind::NonConstant, symbols);
                    }
                    k = semi;
                    continue;
                }
            }
        }
        if (w == "parameter" || w == "localparam") {
            std::size_t semi = k + 1;
            int p = 0, b = 0, br = 0;
            while (semi < end) {
                const auto& t = tokens[semi].text;
                if (t == "(") ++p;
                else if (t == ")" && p > 0) --p;
                else if (t == "[") ++b;
                else if (t == "]" && b > 0) --b;
                else if (t == "{") ++br;
                else if (t == "}" && br > 0) --br;
                else if (p == 0 && b == 0 && br == 0 && t == ";") break;
                ++semi;
            }
            // Skip `parameter type T = ...` (type param, not a value constant)
            if (k + 1 < semi && tokens[k + 1].text != "type") {
                collectDeclaratorsInStatement(tokens, k + 1, semi, SvSymbolKind::Constant, symbols);
            }
            k = semi;
            continue;
        }
        if (w == "input" || w == "output" || w == "inout" || w == "const" ||
            w == "static" || w == "automatic" || isSvDataTypeDeclKeyword(w)) {
            if ((w == "static" || w == "automatic") && k + 1 < end &&
                (tokens[k + 1].text == "function" || tokens[k + 1].text == "task")) {
                continue;
            }
            std::size_t semi = k + 1;
            int p = 0, b = 0, br = 0;
            while (semi < end) {
                const auto& t = tokens[semi].text;
                if (t == "(") ++p;
                else if (t == ")" && p > 0) --p;
                else if (t == "[") ++b;
                else if (t == "]" && b > 0) --b;
                else if (t == "{") ++br;
                else if (t == "}" && br > 0) --br;
                else if (p == 0 && b == 0 && br == 0 && t == ";") break;
                ++semi;
            }
            if (semi < end) {
                // `const` variable in SV is still a variable unless parameter/localparam; treat as NonConstant
                // unless explicitly `parameter`/`localparam` handled above.
                collectDeclaratorsInStatement(tokens, k + 1, semi, SvSymbolKind::NonConstant, symbols);
                k = semi;
            }
            continue;
        }
        // Custom-typed variable declaration inside a package or module: `my_type_t var_a, var_b;` or `pkg::t_e var_a;`
        if (tokens[k].kind == parser::HdlTokenKind::Identifier && !isSvKeywordNotIdent(w)) {
            const bool atStmtBoundary = (k == begin) ||
                tokens[k - 1].text == ";" || tokens[k - 1].text == "begin" ||
                tokens[k - 1].text == "end" || tokens[k - 1].text == "endmodule" ||
                tokens[k - 1].text == "endpackage" ||
                (k >= 2 && tokens[k - 2].text == "package");
            if (atStmtBoundary) {
                std::size_t typeEnd = k + 1;
                if (typeEnd + 1 < end && tokens[typeEnd].text == "::" &&
                    tokens[typeEnd + 1].kind == parser::HdlTokenKind::Identifier) {
                    typeEnd += 2;
                }
                while (typeEnd < end && tokens[typeEnd].text == "[") {
                    const auto cb = findMatchingDelimiterToken(tokens, typeEnd, end, "[", "]");
                    typeEnd = (cb < end) ? cb + 1 : end;
                }
                if (typeEnd < end && tokens[typeEnd].kind == parser::HdlTokenKind::Identifier &&
                    !isSvKeywordNotIdent(tokens[typeEnd].text)) {
                    // Distinguish `<type_t> var_name;` from module instantiation `mod_name inst_name (...);`
                    std::size_t afterVar = typeEnd + 1;
                    while (afterVar < end && tokens[afterVar].text == "[") {
                        const auto cb = findMatchingDelimiterToken(tokens, afterVar, end, "[", "]");
                        afterVar = (cb < end) ? cb + 1 : end;
                    }
                    if (afterVar < end && (tokens[afterVar].text == ";" || tokens[afterVar].text == "," ||
                                           tokens[afterVar].text == "=")) {
                        std::size_t semi = afterVar;
                        int p = 0, b = 0, br = 0;
                        while (semi < end) {
                            const auto& t = tokens[semi].text;
                            if (t == "(") ++p;
                            else if (t == ")" && p > 0) --p;
                            else if (t == "[") ++b;
                            else if (t == "]" && b > 0) --b;
                            else if (t == "{") ++br;
                            else if (t == "}" && br > 0) --br;
                            else if (p == 0 && b == 0 && br == 0 && t == ";") break;
                            ++semi;
                        }
                        if (semi < end) {
                            collectDeclaratorsInStatement(tokens, typeEnd, semi, SvSymbolKind::NonConstant, symbols);
                            k = semi;
                            continue;
                        }
                    }
                }
            }
        }
    }
}

struct ScopedSvDecls {
    std::size_t begin{0};
    std::size_t end{0};
    std::map<std::string, SvSymbolKind> symbols;
    std::vector<std::string> wildcardImports;
    std::map<std::string, std::string> explicitImports;
};

struct ModuleResetSymbolContext {
    std::size_t begin{0};
    std::size_t end{0};
    // Sorted outer-to-inner block scopes within this module (index 0 is the module itself)
    std::vector<ScopedSvDecls> scopes;
};

ModuleResetSymbolContext buildModuleResetSymbolContext(
    const std::vector<parser::HdlToken>& tokens, std::size_t m, std::size_t mEnd) {
    ModuleResetSymbolContext ctx;
    ctx.begin = m;
    ctx.end = mEnd;

    ScopedSvDecls modScope;
    modScope.begin = m;
    modScope.end = mEnd;

    // 1. Parse module header: `module name [import ...;]* [#(params)] [(ports)];`
    std::size_t cur = m + 1;
    if (cur < mEnd && (tokens[cur].text == "automatic" || tokens[cur].text == "static")) ++cur;
    if (cur < mEnd && tokens[cur].kind == parser::HdlTokenKind::Identifier) ++cur;
    while (cur < mEnd && tokens[cur].text == "import") {
        ++cur;
        while (cur < mEnd && tokens[cur].text != ";") {
            if (cur + 2 < mEnd && tokens[cur].kind == parser::HdlTokenKind::Identifier &&
                tokens[cur + 1].text == "::") {
                const std::string pkg = tokens[cur].text;
                const std::string item = tokens[cur + 2].text;
                if (item == "*") modScope.wildcardImports.push_back(pkg);
                else if (tokens[cur + 2].kind == parser::HdlTokenKind::Identifier)
                    modScope.explicitImports[item] = pkg;
                cur += 3;
                continue;
            }
            ++cur;
        }
        if (cur < mEnd && tokens[cur].text == ";") ++cur;
    }
    if (cur + 1 < mEnd && tokens[cur].text == "#" && tokens[cur + 1].text == "(") {
        const auto closeP = findMatchingDelimiterToken(tokens, cur + 1, mEnd, "(", ")");
        if (closeP < mEnd) {
            // Collect ANSI parameter names inside `#(...)` (skipping `parameter type T`)
            int p = 0, b = 0, br = 0;
            std::size_t seg = cur + 2;
            bool isTypeParam = false;
            for (std::size_t k = cur + 2; k <= closeP; ++k) {
                if (k < closeP) {
                    const auto& t = tokens[k].text;
                    if (t == "(") { ++p; continue; }
                    if (t == ")" && p > 0) { --p; continue; }
                    if (t == "[") { ++b; continue; }
                    if (t == "]" && b > 0) { --b; continue; }
                    if (t == "{") { ++br; continue; }
                    if (t == "}" && br > 0) { --br; continue; }
                    if (!(p == 0 && b == 0 && br == 0 && t == ",")) continue;
                }
                if (seg < k) {
                    for (std::size_t q = seg; q < k; ++q) {
                        if (tokens[q].text == "parameter" || tokens[q].text == "localparam") {
                            isTypeParam = (q + 1 < k && tokens[q + 1].text == "type");
                            break;
                        }
                    }
                    if (!isTypeParam) {
                        collectDeclaratorsInStatement(tokens, seg, k, SvSymbolKind::Constant, modScope.symbols);
                    }
                }
                seg = k + 1;
            }
            cur = closeP + 1;
        }
    }
    if (cur < mEnd && tokens[cur].text == "(") {
        const auto closeP = findMatchingDelimiterToken(tokens, cur, mEnd, "(", ")");
        if (closeP < mEnd) {
            // Collect ALL port names as NonConstant (shadows any imported package constant!)
            int p = 0, b = 0, br = 0;
            std::size_t seg = cur + 1;
            for (std::size_t k = cur + 1; k <= closeP; ++k) {
                if (k < closeP) {
                    const auto& t = tokens[k].text;
                    if (t == "(") { ++p; continue; }
                    if (t == ")" && p > 0) { --p; continue; }
                    if (t == "[") { ++b; continue; }
                    if (t == "]" && b > 0) { --b; continue; }
                    if (t == "{") { ++br; continue; }
                    if (t == "}" && br > 0) { --br; continue; }
                    if (!(p == 0 && b == 0 && br == 0 && t == ",")) continue;
                }
                if (seg < k) {
                    collectDeclaratorsInStatement(tokens, seg, k, SvSymbolKind::NonConstant, modScope.symbols);
                }
                seg = k + 1;
            }
            cur = closeP + 1;
        }
    }
    if (cur < mEnd && tokens[cur].text == ";") ++cur;

    // 2. Scan module body at top level, isolating nested `begin ... end` block declarations
    // into their own ScopedSvDecls so block-local enums/params/vars don't leak to sibling blocks
    // while still shadowing outer declarations inside their own block!
    std::vector<ScopedSvDecls> nestedScopes;
    std::vector<std::size_t> beginStack;
    std::vector<std::pair<std::size_t, std::size_t>> topBlocks;
    for (std::size_t k = cur; k < mEnd; ++k) {
        const auto& w = tokens[k].text;
        if (w == "function" || w == "task" || w == "class" || w == "property" || w == "sequence") {
            const std::string endKw = (w == "function") ? "endfunction"
                                    : (w == "task") ? "endtask"
                                    : (w == "class") ? "endclass"
                                    : (w == "property") ? "endproperty" : "endsequence";
            while (k < mEnd && tokens[k].text != endKw) ++k;
            continue;
        }
        if (w == "begin") {
            beginStack.push_back(k);
        } else if (w == "end" && !beginStack.empty()) {
            const auto bStart = beginStack.back();
            beginStack.pop_back();
            ScopedSvDecls blk;
            blk.begin = bStart;
            blk.end = k;
            // Scan only direct declarations inside `[bStart+1, k)` (skipping deeper nested begin..end)
            std::size_t inner = bStart + 1;
            if (inner + 1 < k && tokens[inner].text == ":") inner += 2;
            scanSvDeclarativeRegion(tokens, inner, k, blk.symbols, &blk.wildcardImports, &blk.explicitImports, false);
            if (!blk.symbols.empty() || !blk.wildcardImports.empty() || !blk.explicitImports.empty()) {
                nestedScopes.push_back(std::move(blk));
            }
            if (beginStack.empty()) {
                topBlocks.emplace_back(bStart, k);
            }
        }
    }

    // Scan module-level declarations excluding top-level `begin ... end` bodies (which belong to nestedScopes)
    std::size_t segStart = cur;
    for (const auto& [bStart, bEnd] : topBlocks) {
        if (segStart < bStart) {
            scanSvDeclarativeRegion(tokens, segStart, bStart, modScope.symbols,
                                    &modScope.wildcardImports, &modScope.explicitImports, false);
        }
        segStart = bEnd + 1;
    }
    if (segStart < mEnd) {
        scanSvDeclarativeRegion(tokens, segStart, mEnd, modScope.symbols,
                                &modScope.wildcardImports, &modScope.explicitImports, false);
    }

    ctx.scopes.push_back(std::move(modScope));
    // Sort nested scopes from outer to inner (larger span first)
    std::sort(nestedScopes.begin(), nestedScopes.end(), [](const auto& a, const auto& b) {
        return (a.end - a.begin) > (b.end - b.begin);
    });
    for (auto& ns : nestedScopes) ctx.scopes.push_back(std::move(ns));
    return ctx;
}

} // namespace

void collectSvPackageSymbols(const std::vector<parser::HdlToken>& tokens,
                             SvPackageSymbolIndex& index) {
    for (std::size_t k = 0; k + 2 < tokens.size(); ++k) {
        if (tokens[k].text != "package") continue;
        std::size_t nameIdx = k + 1;
        if (nameIdx < tokens.size() &&
            (tokens[nameIdx].text == "automatic" || tokens[nameIdx].text == "static")) {
            ++nameIdx;
        }
        if (nameIdx >= tokens.size() || tokens[nameIdx].kind != parser::HdlTokenKind::Identifier) continue;
        const std::string pkgName = tokens[nameIdx].text;
        std::size_t pBegin = nameIdx + 1;
        if (pBegin < tokens.size() && tokens[pBegin].text == ";") ++pBegin;
        std::size_t pEnd = pBegin;
        while (pEnd < tokens.size() && tokens[pEnd].text != "endpackage") ++pEnd;
        scanSvDeclarativeRegion(tokens, pBegin, pEnd, index.packages[pkgName].members, nullptr, nullptr, false);
        k = pEnd;
    }
}

void checkFlipFlopAsyncResetCoverage(
    AnalysisResult& result, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens,
    const SvPackageSymbolIndex* projectPackages) {
    const auto constantBit = [](const parser::HdlToken& token) -> std::optional<bool> {
        if (token.kind != parser::HdlTokenKind::Number) return std::nullopt;
        auto text = lower(token.text);
        text.erase(std::remove(text.begin(), text.end(), '_'), text.end());
        static const std::set<std::string> zeros{
            "0", "'0", "1'b0", "1'd0", "1'h0", "1'o0"
        };
        static const std::set<std::string> ones{
            "1", "'1", "1'b1", "1'd1", "1'h1", "1'o1"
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
        if (last == first + 3 &&
            (tokens[first + 1].text == "==" || tokens[first + 1].text == "===" ||
             tokens[first + 1].text == "!=" || tokens[first + 1].text == "!==")) {
            const bool negate = (tokens[first + 1].text == "!=" || tokens[first + 1].text == "!==");
            if (tokens[first].kind == parser::HdlTokenKind::Identifier) {
                if (const auto bit = constantBit(tokens[first + 2]))
                    return std::pair{tokens[first].text, negate ? !*bit : *bit};
            } else if (tokens[first + 2].kind == parser::HdlTokenKind::Identifier) {
                if (const auto bit = constantBit(tokens[first]))
                    return std::pair{tokens[first + 2].text, negate ? !*bit : *bit};
            }
        }
        return std::nullopt;
    };
    const auto collectConcatTargetsBackward = [&](std::size_t boundStart, std::size_t op,
                                                  std::vector<std::size_t>& outTargets) -> bool {
        if (op <= boundStart || tokens[op - 1].text != "}") return false;
        auto cursor = op;
        std::function<bool(unsigned)> collect = [&](unsigned depth) -> bool {
            if (cursor <= boundStart || depth > 64) return false;
            --cursor;
            if (tokens[cursor].text == "]") {
                int bDepth = 1;
                while (cursor > boundStart && bDepth > 0) {
                    --cursor;
                    if (tokens[cursor].text == "]") ++bDepth;
                    else if (tokens[cursor].text == "[") --bDepth;
                }
                if (bDepth != 0 || cursor <= boundStart) return false;
                --cursor;
                while (cursor > boundStart && tokens[cursor].text == "]") {
                    int b2 = 1;
                    while (cursor > boundStart && b2 > 0) {
                        --cursor;
                        if (tokens[cursor].text == "]") ++b2;
                        else if (tokens[cursor].text == "[") --b2;
                    }
                    if (b2 != 0 || cursor <= boundStart) return false;
                    --cursor;
                }
                if (tokens[cursor].kind == parser::HdlTokenKind::Identifier) {
                    outTargets.push_back(cursor);
                    return true;
                }
                return false;
            }
            if (tokens[cursor].kind == parser::HdlTokenKind::Identifier) {
                outTargets.push_back(cursor);
                return true;
            }
            if (tokens[cursor].text != "}") return false;
            if (!collect(depth + 1)) return false;
            while (cursor > boundStart && tokens[cursor - 1].text == ",") {
                --cursor;
                if (!collect(depth + 1)) return false;
            }
            if (cursor <= boundStart || tokens[cursor - 1].text != "{") return false;
            --cursor;
            return true;
        };
        if (!collect(0)) {
            outTargets.clear();
            return false;
        }
        return !outTargets.empty();
    };
    struct AssignmentSite {
        std::size_t segmentBegin{};
        std::size_t op{};
        bool isBlocking{false};
    };
    // Shared nesting-aware statement/assignment scanner used by both `targets()` and
    // `collectBitCoverage()` so statement boundaries are judged strictly at top-level
    // nesting (`parenDepth == 0 && bracketDepth == 0 && braceDepth == 0`) and never split
    // bit-selects (`q[11:0]`), indexed part-selects (`q[(i+1)*4 +: 4]`), parenthesized
    // indices (`q[(i+1)]`), nested subscripts (`mem[arr[i]][3:0]`), concatenations
    // (`{ok, q[11:0]}`), or ternary RHS expressions.
    const auto scanAssignments = [&](std::size_t begin, std::size_t end,
                                     std::set<std::string>& loopInductionVars,
                                     const std::function<void(const AssignmentSite&)>& onAssign) {
        static const std::set<std::string> declarations{
            "reg", "wire", "logic", "bit", "byte", "shortint", "int",
            "longint", "integer", "time", "realtime"
        };
        // Identify all `for (...)` header ranges and their induction variables so
        // loop indices (e.g. `for (step=0; step<4; step=step+1)`) are never
        // mistaken for unreset flip-flop storage targets.
        std::set<std::size_t> forHeaderTokens;
        for (auto k = begin; k + 1 < end; ++k) {
            if (tokens[k].text == "for" && tokens[k + 1].text == "(") {
                const auto hClose = closeParen(tokens, k + 1);
                if (hClose >= end) continue;
                for (auto h = k; h <= hClose; ++h) forHeaderTokens.insert(h);
                // First assignment target before first ';' in `for (init; cond; step)` is induction var
                for (auto h = k + 2; h < hClose && tokens[h].text != ";"; ++h) {
                    if (tokens[h].kind == parser::HdlTokenKind::Identifier &&
                        h + 1 < hClose && tokens[h + 1].text == "=") {
                        loopInductionVars.insert(tokens[h].text);
                        break;
                    }
                }
                k = hClose;
            }
        }
        auto isCaseLabelExpr = [&](std::size_t from) -> bool {
            int p = 0, b = 0, c = 0, tern = 0;
            for (auto k = from; k < end; ++k) {
                const auto& tok = tokens[k].text;
                if (tok == "(") ++p;
                else if (tok == ")") { if (p > 0) --p; }
                else if (tok == "[") ++b;
                else if (tok == "]") { if (b > 0) --b; }
                else if (tok == "{") ++c;
                else if (tok == "}") { if (c > 0) --c; }
                else if (p == 0 && b == 0 && c == 0) {
                    if (tok == "?") ++tern;
                    else if (tok == ":") {
                        if (tern > 0) --tern;
                        else return true;
                    } else if (tok == ";" || tok == "begin" || tok == "end" ||
                               tok == "else" || tok == "endcase") {
                        return false;
                    }
                }
            }
            return false;
        };
        auto segment = begin;
        int parenDepth = 0;
        int bracketDepth = 0;
        int braceDepth = 0;
        int ternaryDepth = 0;
        bool inRhs = false;
        const auto atTopLevel = [&]() {
            return parenDepth == 0 && bracketDepth == 0 && braceDepth == 0;
        };
        for (auto at = begin; at < end; ++at) {
            if (forHeaderTokens.contains(at)) {
                segment = at + 1;
                parenDepth = 0;
                bracketDepth = 0;
                braceDepth = 0;
                ternaryDepth = 0;
                inRhs = false;
                continue;
            }
            const auto& text = tokens[at].text;
            if (text == "(") {
                ++parenDepth;
                continue;
            }
            if (text == ")") {
                if (parenDepth > 0) --parenDepth;
                if (atTopLevel() && !inRhs) segment = at + 1;
                continue;
            }
            if (text == "[") {
                ++bracketDepth;
                continue;
            }
            if (text == "]") {
                if (bracketDepth > 0) --bracketDepth;
                continue;
            }
            if (text == "{") {
                ++braceDepth;
                continue;
            }
            if (text == "}") {
                if (braceDepth > 0) --braceDepth;
                continue;
            }
            if (!atTopLevel()) continue;

            if (text == ";") {
                segment = at + 1;
                ternaryDepth = 0;
                inRhs = false;
                continue;
            }
            if (text == "begin") {
                if (at + 2 < end && tokens[at + 1].text == ":" &&
                    tokens[at + 2].kind == parser::HdlTokenKind::Identifier) {
                    at += 2;
                }
                segment = at + 1;
                ternaryDepth = 0;
                inRhs = false;
                continue;
            }
            if (text == "end" || text == "else" || text == "endcase" || text == "do") {
                segment = at + 1;
                ternaryDepth = 0;
                inRhs = false;
                continue;
            }
            if (inRhs && text == "?") {
                ++ternaryDepth;
                continue;
            }
            if (text == ":") {
                if (inRhs && ternaryDepth > 0) {
                    --ternaryDepth;
                    continue;
                }
                segment = at + 1;
                ternaryDepth = 0;
                inRhs = false;
                continue;
            }
            if (inRhs) continue;
            if (text != "=" && text != "<=") continue;
            if (isCaseLabelExpr(at + 1)) continue;
            bool declaration = false;
            for (auto cursor = segment; cursor < at; ++cursor)
                declaration |= declarations.contains(tokens[cursor].text);
            if (declaration) {
                inRhs = true;
                continue;
            }
            onAssign(AssignmentSite{segment, at, text == "="});
            inRhs = true;
        }
    };
    const auto targets = [&](std::size_t begin, std::size_t end) {
        std::map<std::string, std::size_t> found;
        std::set<std::string> loopInductionVars;
        scanAssignments(begin, end, loopInductionVars, [&](const AssignmentSite& site) {
            if (const auto target = simpleAssignmentTarget(tokens, site.segmentBegin, site.op)) {
                const auto& tname = tokens[*target].text;
                if (!loopInductionVars.contains(tname) || !site.isBlocking) {
                    found.try_emplace(tname, *target);
                }
            } else {
                std::vector<std::size_t> concatTargets;
                if (collectConcatTargetsBackward(site.segmentBegin, site.op, concatTargets)) {
                    for (const auto t : concatTargets) {
                        const auto& tname = tokens[t].text;
                        if (!loopInductionVars.contains(tname) || !site.isBlocking) {
                            found.try_emplace(tname, t);
                        }
                    }
                }
            }
        });
        return found;
    };

    // Build scoped package symbol index (project packages + same-file packages) and same-file $unit scope.
    SvPackageSymbolIndex localAndProjectPackages;
    if (projectPackages) localAndProjectPackages = *projectPackages;
    collectSvPackageSymbols(tokens, localAndProjectPackages);

    ScopedSvDecls unitScope;
    unitScope.begin = 0;
    unitScope.end = tokens.size();
    scanSvDeclarativeRegion(tokens, 0, tokens.size(), unitScope.symbols,
                            &unitScope.wildcardImports, &unitScope.explicitImports, true);

    // Precompute module boundaries, lexical-scoped parameter/localparam symbols, and packed/unpacked
    // register dimensions once per module (O(N)) for sound symbolic bounded-loop reset coverage.
    std::vector<detail::ResetModuleScopeInfo> moduleParams;
    std::vector<ModuleResetSymbolContext> moduleSymbolContexts;
    for (std::size_t m = 0; m < tokens.size(); ++m) {
        if (tokens[m].text != "module" && tokens[m].text != "macromodule") continue;
        std::size_t mEnd = m + 1;
        while (mEnd < tokens.size() && tokens[mEnd].text != "endmodule") ++mEnd;
        moduleParams.push_back(detail::buildResetModuleScopeInfo(tokens, m, mEnd));
        moduleSymbolContexts.push_back(buildModuleResetSymbolContext(tokens, m, mEnd));
        m = mEnd;
    }
    static const detail::ResetModuleScopeInfo emptyModuleParams{};
    const auto moduleInfoForToken = [&](std::size_t pos) -> const detail::ResetModuleScopeInfo& {
        auto it = std::upper_bound(moduleParams.begin(), moduleParams.end(), pos,
            [](std::size_t p, const detail::ResetModuleScopeInfo& entry) { return p < entry.begin; });
        if (it != moduleParams.begin()) {
            --it;
            if (pos >= it->begin && pos <= it->end) return *it;
        }
        return emptyModuleParams;
    };
    static const ModuleResetSymbolContext emptyModuleSymCtx{};
    const auto moduleSymCtxForToken = [&](std::size_t pos) -> const ModuleResetSymbolContext& {
        auto it = std::upper_bound(moduleSymbolContexts.begin(), moduleSymbolContexts.end(), pos,
            [](std::size_t p, const ModuleResetSymbolContext& entry) { return p < entry.begin; });
        if (it != moduleSymbolContexts.begin()) {
            --it;
            if (pos >= it->begin && pos <= it->end) return *it;
        }
        return emptyModuleSymCtx;
    };

    const auto lookupPackageSymbol = [&](const std::string& pkg, const std::string& member)
        -> std::optional<SvSymbolKind> {
        const auto pit = localAndProjectPackages.packages.find(pkg);
        if (pit == localAndProjectPackages.packages.end()) return std::nullopt;
        const auto mit = pit->second.members.find(member);
        if (mit == pit->second.members.end()) return std::nullopt;
        return mit->second;
    };

    const auto isScopedConstantAt = [&](std::size_t pos, const std::string& name) -> bool {
        const auto& mctx = moduleSymCtxForToken(pos);
        // 1. Check enclosing scopes within this module from INNERMOST to OUTERMOST (shadowing!)
        std::vector<const ScopedSvDecls*> activeScopes;
        for (const auto& sc : mctx.scopes) {
            if (pos >= sc.begin && pos <= sc.end) activeScopes.push_back(&sc);
        }
        for (auto it = activeScopes.rbegin(); it != activeScopes.rend(); ++it) {
            const auto& sc = **it;
            if (const auto sit = sc.symbols.find(name); sit != sc.symbols.end()) {
                return sit->second == SvSymbolKind::Constant;
            }
            if (const auto eit = sc.explicitImports.find(name); eit != sc.explicitImports.end()) {
                const auto kind = lookupPackageSymbol(eit->second, name);
                return kind.has_value() && *kind == SvSymbolKind::Constant;
            }
            bool foundConst = false, foundNonConst = false;
            for (const auto& pkg : sc.wildcardImports) {
                if (const auto kind = lookupPackageSymbol(pkg, name)) {
                    if (*kind == SvSymbolKind::Constant) foundConst = true;
                    else foundNonConst = true;
                }
            }
            if (foundConst || foundNonConst) return foundConst && !foundNonConst;
        }
        // 2. Fallback to same-file $unit declarations and $unit imports (never unrelated modules!)
        if (const auto sit = unitScope.symbols.find(name); sit != unitScope.symbols.end()) {
            return sit->second == SvSymbolKind::Constant;
        }
        if (const auto eit = unitScope.explicitImports.find(name); eit != unitScope.explicitImports.end()) {
            const auto kind = lookupPackageSymbol(eit->second, name);
            return kind.has_value() && *kind == SvSymbolKind::Constant;
        }
        bool foundConst = false, foundNonConst = false;
        for (const auto& pkg : unitScope.wildcardImports) {
            if (const auto kind = lookupPackageSymbol(pkg, name)) {
                if (*kind == SvSymbolKind::Constant) foundConst = true;
                else foundNonConst = true;
            }
        }
        return foundConst && !foundNonConst;
    };

    for (std::size_t index = 0; index + 3 < tokens.size(); ++index) {
        if ((tokens[index].text != "always" && tokens[index].text != "always_ff") ||
            tokens[index + 1].text != "@" ||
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
                bool hasIdentifier = false, hasNonConstantIdent = false, supported = true;
                for (auto rhs = op + 1; rhs < rhsEnd; ++rhs) {
                    const auto& token = tokens[rhs];
                    if (token.kind == parser::HdlTokenKind::Identifier) {
                        // Package-qualified `pkg::member`: verify pkg::member is a resolved Constant!
                        if (rhs + 2 < rhsEnd && tokens[rhs + 1].text == "::" &&
                            tokens[rhs + 2].kind == parser::HdlTokenKind::Identifier) {
                            hasIdentifier = true;
                            const auto kind = lookupPackageSymbol(token.text, tokens[rhs + 2].text);
                            if (!kind.has_value() || *kind != SvSymbolKind::Constant) {
                                hasNonConstantIdent = true;
                            }
                            if (rhs + 3 < rhsEnd && tokens[rhs + 3].text == "(") supported = false;
                            rhs += 2;
                            continue;
                        }
                        // Ignore struct/member field names after `.` (the base object already decides constness)
                        if (rhs > op + 1 && tokens[rhs - 1].text == ".") continue;
                        hasIdentifier = true;
                        if (!isScopedConstantAt(rhs, token.text)) {
                            hasNonConstantIdent = true;
                        }
                        if (rhs + 1 < rhsEnd && tokens[rhs + 1].text == "(") supported = false;
                    }
                    if (token.text.starts_with("$") || token.text == ";" ||
                        token.text == "begin" || token.text == "end") supported = false;
                }
                std::vector<std::size_t> assignmentTargets;
                if (const auto target = simpleAssignmentTarget(tokens, bodyStart, op)) {
                    if (processTargets.contains(tokens[*target].text)) assignmentTargets.push_back(*target);
                } else if (collectConcatTargetsBackward(bodyStart, op, assignmentTargets)) {
                    for (const auto target : assignmentTargets)
                        processTargets.try_emplace(tokens[target].text, target);
                }
                if (assignmentTargets.empty()) continue;
                if (!supported) {
                    for (const auto target : assignmentTargets)
                        coverage.try_emplace(tokens[target].text, false);
                } else if (!hasIdentifier || !hasNonConstantIdent) {
                    for (const auto target : assignmentTargets) coverage[tokens[target].text] = true;
                } else {
                    // Each non-constant RHS identifier inserts only the first
                    // absent target, then breaks. Do not eagerly seed every
                    // concat target: absent keys do not produce native reports.
                    for (auto rhs = op + 1; rhs < rhsEnd; ++rhs) {
                        if (tokens[rhs].kind != parser::HdlTokenKind::Identifier) continue;
                        if (rhs + 2 < rhsEnd && tokens[rhs + 1].text == "::" &&
                            tokens[rhs + 2].kind == parser::HdlTokenKind::Identifier) {
                            const auto kind = lookupPackageSymbol(tokens[rhs].text, tokens[rhs + 2].text);
                            rhs += 2;
                            if (kind.has_value() && *kind == SvSymbolKind::Constant) continue;
                        } else if (isScopedConstantAt(rhs, tokens[rhs].text)) {
                            continue;
                        }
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

        std::map<std::string, std::size_t> asyncResetTargets;
        std::vector<std::pair<std::size_t, std::size_t>> asyncResetBranches;
        std::set<std::string> usedAsyncControls;
        usedAsyncControls.insert(resetCondition->first);
        auto chainIf = resetIf;
        bool hasSyncData = false;
        std::size_t syncBegin = bodyEnd;
        std::size_t syncEnd = bodyEnd;
        std::map<std::string, std::size_t> syncDataTargets;
        auto unwrapSingleBlockIf = [&](std::size_t stmtBegin, std::size_t limit) -> std::size_t {
            auto cur = stmtBegin;
            while (cur < limit && tokens[cur].text == "begin") {
                const auto blockEnd = statementEnd(tokens, cur);
                if (blockEnd > limit || blockEnd <= cur + 1) break;
                auto inner = cur + 1;
                if (inner + 1 < blockEnd && tokens[inner].text == ":" &&
                    tokens[inner + 1].kind == parser::HdlTokenKind::Identifier) {
                    inner += 2;
                }
                if (inner >= blockEnd || tokens[inner].text == "end") break;
                const auto innerEnd = statementEnd(tokens, inner);
                if (innerEnd < blockEnd && tokens[innerEnd].text == "end" &&
                    innerEnd + 1 == blockEnd) {
                    cur = inner;
                    continue;
                }
                break;
            }
            return cur;
        };
        while (chainIf + 2 < bodyEnd && tokens[chainIf].text == "if" &&
               tokens[chainIf + 1].text == "(") {
            const auto chainConditionEnd = closeParen(tokens, chainIf + 1);
            if (chainConditionEnd >= bodyEnd) break;
            const auto branchBegin = chainConditionEnd + 1;
            const auto branchEnd = statementEnd(tokens, branchBegin);
            if (branchEnd > bodyEnd) break;
            asyncResetBranches.emplace_back(branchBegin, branchEnd);
            for (const auto& [name, token] : targets(branchBegin, branchEnd))
                asyncResetTargets.try_emplace(name, token);
            if (branchEnd >= bodyEnd || tokens[branchEnd].text != "else" ||
                branchEnd + 1 >= bodyEnd) break;
            const auto next = branchEnd + 1;
            const auto candidateIf = unwrapSingleBlockIf(next, bodyEnd);
            if (candidateIf + 1 < bodyEnd && tokens[candidateIf].text == "if" &&
                tokens[candidateIf + 1].text == "(") {
                const auto nextCondEnd = closeParen(tokens, candidateIf + 1);
                const auto nextCond = (nextCondEnd < bodyEnd)
                    ? condition(candidateIf + 1, nextCondEnd)
                    : std::nullopt;
                // Only treat an `else if (...)` (or single-block `else begin if (...) end`)
                // arm as another asynchronous reset/set branch when its condition matches a
                // distinct unused asynchronous edge in `@(...)` (leaving at least one edge
                // in `edges` for the clock). Otherwise it is an ordinary synchronous
                // enable/data branch and the entire remainder of the statement belongs to
                // synchronous data logic.
                const bool isRealAsyncBranch =
                    nextCond.has_value() &&
                    edges.contains(nextCond->first) &&
                    edges.at(nextCond->first) == nextCond->second &&
                    !usedAsyncControls.contains(nextCond->first) &&
                    (usedAsyncControls.size() + 1 < edges.size());
                if (isRealAsyncBranch) {
                    usedAsyncControls.insert(nextCond->first);
                    chainIf = candidateIf;
                    continue;
                }
            }
            const auto finalEnd = statementEnd(tokens, next);
            if (finalEnd > bodyEnd) break;
            syncBegin = next;
            syncEnd = finalEnd;
            syncDataTargets = targets(syncBegin, syncEnd);
            hasSyncData = true;
            break;
        }
        if (hasSyncData) {
            for (const auto& [name, token] : syncDataTargets) {
                if (asyncResetTargets.contains(name)) continue;
                emit(result, "GJB10157.7.1.1", source,
                     tokens[token].line, 1,
                     "always语句中混合使用有复位和无复位的触发器：触发器“" +
                         name + "”未进行复位");
            }
            // Bit/element-level async reset coverage check (I05 / R-6-2 / M3C-P1-05):
            // Verify that partial-bit, unpacked-array, or bounded-loop resets in the reset branch
            // provably and unconditionally cover every bit/element written in the data branch.
            struct BitTargetCov {
                std::size_t token{};
                bool whole{false};
                bool hasDynamic{false};
                bool hasPartialPackedOnUnpacked{false};
                std::set<long long> bits;
                std::vector<detail::ResetSymInterval> packedIntervals;
                std::vector<detail::ResetSymInterval> unpacked1dWholeIntervals;
                std::vector<detail::ResetSymInterval> unpackedFullPackedIntervals;
            };
            const auto& modInfo = moduleInfoForToken(index);

            struct SubscriptClause {
                std::size_t open{};
                std::size_t close{};
                std::size_t sepPos{}; // == close when plain single index
                std::string sepKind;  // "", ":", "+:", "-:"
            };
            auto parseSubscriptChain = [&](std::size_t identTok, std::size_t atomEnd,
                                           std::vector<SubscriptClause>& subsOut) -> bool {
                subsOut.clear();
                std::size_t pos = identTok + 1;
                while (pos < atomEnd) {
                    if (tokens[pos].text != "[") return false;
                    int bDepth = 0, pDepth = 0;
                    std::size_t bClose = atomEnd, sepPos = atomEnd;
                    std::string sepKind;
                    for (std::size_t k = pos; k < atomEnd; ++k) {
                        const auto& tk = tokens[k].text;
                        if (tk == "[") ++bDepth;
                        else if (tk == "]") {
                            if (--bDepth == 0) { bClose = k; break; }
                        } else if (tk == "(") ++pDepth;
                        else if (tk == ")") { if (pDepth > 0) --pDepth; }
                        else if (bDepth == 1 && pDepth == 0 && sepPos == atomEnd &&
                                 (tk == ":" || tk == "+:" || tk == "-:")) {
                            sepPos = k;
                            sepKind = tk;
                        }
                    }
                    if (bClose == atomEnd) return false;
                    subsOut.push_back(SubscriptClause{pos, bClose, sepPos == atomEnd ? bClose : sepPos, std::move(sepKind)});
                    pos = bClose + 1;
                }
                return true;
            };

            auto evalConcreteSubscriptRange = [&](const SubscriptClause& sc,
                                                  std::map<std::string, detail::ResetSymExpr>& symEnv,
                                                  std::map<std::string, long long>& defEnv,
                                                  long long& loOut, long long& hiOut) -> bool {
                std::map<std::string, long long> localAtomDefs = modInfo.atomDefaultValues;
                detail::ResetModuleScopeInfo evalCtx = modInfo;
                for (const auto& [dn, dv] : defEnv) evalCtx.defaultParamValues[dn] = dv;
                if (sc.sepKind.empty()) {
                    const auto v = detail::evalResetSymExpr(tokens, sc.open + 1, sc.close, symEnv, defEnv, &localAtomDefs);
                    if (!v) return false;
                    evalCtx.atomDefaultValues = localAtomDefs;
                    const auto dv = evalCtx.evalAtDefaults(*v);
                    if (!dv) return false;
                    loOut = hiOut = *dv;
                    return true;
                }
                const auto l = detail::evalResetSymExpr(tokens, sc.open + 1, sc.sepPos, symEnv, defEnv, &localAtomDefs);
                const auto r = detail::evalResetSymExpr(tokens, sc.sepPos + 1, sc.close, symEnv, defEnv, &localAtomDefs);
                if (!l || !r) return false;
                evalCtx.atomDefaultValues = localAtomDefs;
                const auto dl = evalCtx.evalAtDefaults(*l);
                const auto dr = evalCtx.evalAtDefaults(*r);
                if (!dl || !dr) return false;
                if (sc.sepKind == ":") {
                    loOut = std::min(*dl, *dr);
                    hiOut = std::max(*dl, *dr);
                    return (hiOut - loOut) <= 4096;
                }
                if (sc.sepKind == "+:" && *dr > 0 && *dr <= 4096) {
                    loOut = *dl;
                    hiOut = *dl + *dr - 1;
                    return true;
                }
                if (sc.sepKind == "-:" && *dr > 0 && *dr <= 4096) {
                    loOut = *dl - *dr + 1;
                    hiOut = *dl;
                    return true;
                }
                return false;
            };

            // Prebuild visible symbolic & default param environment for this always block
            std::map<std::string, detail::ResetSymExpr> alwaysSymEnv;
            std::map<std::string, long long> alwaysDefEnv;
            {
                std::vector<const detail::ResetScopedParam*> visible;
                for (const auto& sp : modInfo.scopedParams) {
                    if (sp.declPos <= index && index >= sp.scopeBegin && index <= sp.scopeEnd) {
                        visible.push_back(&sp);
                    }
                }
                std::stable_sort(visible.begin(), visible.end(),
                    [](const detail::ResetScopedParam* a, const detail::ResetScopedParam* b) {
                        const auto sA = a->scopeEnd - a->scopeBegin;
                        const auto sB = b->scopeEnd - b->scopeBegin;
                        if (sA != sB) return sA > sB;
                        return a->declPos < b->declPos;
                    });
                for (const auto* sp : visible) {
                    if (sp->symExpr) alwaysSymEnv[sp->name] = *sp->symExpr;
                    if (sp->defaultValue) alwaysDefEnv[sp->name] = *sp->defaultValue;
                }
            }

            const auto collectBitCoverage = [&](std::size_t segBegin, std::size_t segEnd, bool isResetBranch) {
                std::map<std::string, BitTargetCov> out;
                auto recordAtom = [&](std::size_t identTok, std::size_t atomEnd,
                                      const std::vector<detail::ActiveResetLoop>& activeLoops,
                                      bool isUnconditional) {
                    const std::string& name = tokens[identTok].text;
                    auto& cov = out[name];
                    if (cov.token == 0) cov.token = identTok;
                    if (identTok + 1 >= atomEnd || tokens[identTok + 1].text != "[") {
                        cov.whole = true;
                        return;
                    }
                    std::vector<SubscriptClause> subs;
                    if (!parseSubscriptChain(identTok, atomEnd, subs) || subs.empty()) {
                        cov.hasDynamic = true;
                        return;
                    }

                    const detail::ResetRegDecl* decl = modInfo.lookupRegDecl(name, index);

                    // Data branch: keep exact legacy bit/dynamic tracking (distinguishing unpacked vs packed)
                    if (!isResetBranch) {
                        if (decl && !decl->unpackedDims.empty()) {
                            cov.hasDynamic = true;
                            return;
                        }
                        if (subs.size() != 1) {
                            cov.hasDynamic = true;
                            return;
                        }
                        long long lo = 0, hi = 0;
                        if (evalConcreteSubscriptRange(subs[0], alwaysSymEnv, alwaysDefEnv, lo, hi)) {
                            for (long long b = lo; b <= hi; ++b) cov.bits.insert(b);
                        } else {
                            cov.hasDynamic = true;
                        }
                        return;
                    }

                    // Reset branch: distinguish unpacked array dimensions from packed vector dimensions!
                    if (decl && !decl->unpackedDims.empty()) {
                        if (!isUnconditional || decl->hasUnknownUnpackedDim) {
                            cov.hasDynamic = true;
                            return;
                        }
                        const std::size_t U = decl->unpackedDims.size();
                        if (subs.size() == U) {
                            // Whole unpacked element assignment (all packed bits of each element written)
                            std::set<int> usedLoopIds;
                            if (U == 1) {
                                const auto& sc = subs[0];
                                std::optional<detail::MatchedLoopIndex> matched;
                                if (sc.sepKind.empty()) {
                                    matched = detail::matchResetLoopIndexExpr(
                                        tokens, sc.open + 1, sc.close, activeLoops, modInfo, index);
                                } else {
                                    matched = detail::matchResetLoopPartSelect(
                                        tokens, sc.open + 1, sc.sepPos, sc.sepKind, sc.sepPos + 1, sc.close,
                                        activeLoops, modInfo, index);
                                }
                                if (matched) {
                                    cov.unpacked1dWholeIntervals.push_back({matched->lo, matched->hi});
                                } else {
                                    cov.hasDynamic = true;
                                }
                                return;
                            }
                            // Multi-dimensional unpacked array (U >= 2): every dimension must be
                            // covered in full by a distinct active loop (or single-element constant).
                            bool allDimsCovered = true;
                            for (std::size_t d = 0; d < U; ++d) {
                                const auto& sc = subs[d];
                                std::optional<detail::MatchedLoopIndex> matched;
                                if (sc.sepKind.empty()) {
                                    matched = detail::matchResetLoopIndexExpr(
                                        tokens, sc.open + 1, sc.close, activeLoops, modInfo, index);
                                } else {
                                    matched = detail::matchResetLoopPartSelect(
                                        tokens, sc.open + 1, sc.sepPos, sc.sepKind, sc.sepPos + 1, sc.close,
                                        activeLoops, modInfo, index);
                                }
                                if (!matched) { allDimsCovered = false; break; }
                                if (matched->loopIdx >= 0) {
                                    if (!usedLoopIds.insert(matched->loopIdx).second) {
                                        // Same loop induction var reused across 2 dimensions (diagonal only!)
                                        allDimsCovered = false;
                                        break;
                                    }
                                }
                                if (!detail::resetSymIntervalCoversRange(matched->lo, matched->hi, decl->unpackedDims[d])) {
                                    allDimsCovered = false;
                                    break;
                                }
                            }
                            if (allDimsCovered) {
                                cov.whole = true;
                            } else {
                                cov.hasDynamic = true;
                            }
                            return;
                        }
                        if (subs.size() == U + 1 && decl->packedDims.size() == 1 && !decl->hasUnknownPackedDim) {
                            // Packed bit/slice write on an unpacked element (e.g. `ram[i][15:0] <= 0;` or `ram[i][j] <= 0;`)
                            std::set<int> usedLoopIds;
                            bool allUnpackedCovered = true;
                            for (std::size_t d = 0; d < U; ++d) {
                                const auto& sc = subs[d];
                                std::optional<detail::MatchedLoopIndex> matched;
                                if (sc.sepKind.empty()) {
                                    matched = detail::matchResetLoopIndexExpr(
                                        tokens, sc.open + 1, sc.close, activeLoops, modInfo, index);
                                } else {
                                    matched = detail::matchResetLoopPartSelect(
                                        tokens, sc.open + 1, sc.sepPos, sc.sepKind, sc.sepPos + 1, sc.close,
                                        activeLoops, modInfo, index);
                                }
                                if (!matched) { allUnpackedCovered = false; break; }
                                if (matched->loopIdx >= 0 && !usedLoopIds.insert(matched->loopIdx).second) {
                                    allUnpackedCovered = false;
                                    break;
                                }
                                if (!detail::resetSymIntervalCoversRange(matched->lo, matched->hi, decl->unpackedDims[d])) {
                                    allUnpackedCovered = false;
                                    break;
                                }
                            }
                            if (!allUnpackedCovered) {
                                cov.hasDynamic = true;
                                return;
                            }
                            const auto& psc = subs[U];
                            std::optional<detail::MatchedLoopIndex> pMatched;
                            if (psc.sepKind.empty()) {
                                pMatched = detail::matchResetLoopIndexExpr(
                                    tokens, psc.open + 1, psc.close, activeLoops, modInfo, index);
                            } else {
                                pMatched = detail::matchResetLoopPartSelect(
                                    tokens, psc.open + 1, psc.sepPos, psc.sepKind, psc.sepPos + 1, psc.close,
                                    activeLoops, modInfo, index);
                            }
                            if (!pMatched || (pMatched->loopIdx >= 0 && !usedLoopIds.insert(pMatched->loopIdx).second)) {
                                cov.hasDynamic = true;
                                return;
                            }
                            cov.unpackedFullPackedIntervals.push_back({pMatched->lo, pMatched->hi});
                            cov.hasPartialPackedOnUnpacked = true;
                            return;
                        }
                        cov.hasDynamic = true;
                        return;
                    }

                    // Packed vector (no unpacked dimensions) or undeclared signal
                    if (subs.size() != 1) {
                        cov.hasDynamic = true;
                        return;
                    }
                    const auto& sc = subs[0];
                    if (isUnconditional && !activeLoops.empty() && decl &&
                        decl->packedDims.size() == 1 && !decl->hasUnknownPackedDim) {
                        std::optional<detail::MatchedLoopIndex> matched;
                        if (sc.sepKind.empty()) {
                            matched = detail::matchResetLoopIndexExpr(
                                tokens, sc.open + 1, sc.close, activeLoops, modInfo, index);
                        } else {
                            matched = detail::matchResetLoopPartSelect(
                                tokens, sc.open + 1, sc.sepPos, sc.sepKind, sc.sepPos + 1, sc.close,
                                activeLoops, modInfo, index);
                        }
                        if (matched) {
                            cov.packedIntervals.push_back({matched->lo, matched->hi});
                            if (matched->lo.isConcrete() && matched->hi.isConcrete() &&
                                matched->hi.constant >= matched->lo.constant &&
                                matched->hi.constant - matched->lo.constant <= 4096) {
                                for (long long b = matched->lo.constant; b <= matched->hi.constant; ++b) {
                                    cov.bits.insert(b);
                                }
                            } else {
                                // Symbolic loop interval: will be proven whole in finalization if complete;
                                // otherwise must remain flagged as non-complete!
                                cov.hasDynamic = true;
                            }
                            return;
                        }
                        cov.hasDynamic = true;
                        return;
                    }
                    // Plain non-loop (or conditional) packed subscript: concrete literal/param bit or slice
                    if (activeLoops.empty() || !isUnconditional) {
                        // Inside a conditional branch of a loop (e.g. `if (en) v[i] <= 0;`), `evalConcrete`
                        // fails on `i` and marks `cov.hasDynamic = true`.
                        long long lo = 0, hi = 0;
                        if (evalConcreteSubscriptRange(sc, alwaysSymEnv, alwaysDefEnv, lo, hi)) {
                            if (isUnconditional) {
                                cov.packedIntervals.push_back({
                                    detail::ResetSymExpr::fromConst(lo),
                                    detail::ResetSymExpr::fromConst(hi)
                                });
                            }
                            for (long long b = lo; b <= hi; ++b) cov.bits.insert(b);
                        } else {
                            cov.hasDynamic = true;
                        }
                        return;
                    }
                    cov.hasDynamic = true;
                };

                std::function<void(std::size_t, std::size_t, unsigned,
                                   const std::vector<detail::ActiveResetLoop>&, bool)> parseLhsRange =
                    [&](std::size_t a, std::size_t b, unsigned depth,
                        const std::vector<detail::ActiveResetLoop>& activeLoops, bool isUnconditional) {
                    if (a >= b || depth > 32) return;
                    if (tokens[a].text == "{" && tokens[b - 1].text == "}") {
                        auto itemStart = a + 1;
                        int d = 0;
                        for (auto k = a + 1; k < b - 1; ++k) {
                            if (tokens[k].text == "{" || tokens[k].text == "[" || tokens[k].text == "(") ++d;
                            else if (tokens[k].text == "}" || tokens[k].text == "]" || tokens[k].text == ")") --d;
                            else if (d == 0 && tokens[k].text == ",") {
                                parseLhsRange(itemStart, k, depth + 1, activeLoops, isUnconditional);
                                itemStart = k + 1;
                            }
                        }
                        parseLhsRange(itemStart, b - 1, depth + 1, activeLoops, isUnconditional);
                        return;
                    }
                    if (tokens[a].kind == parser::HdlTokenKind::Identifier) {
                        recordAtom(a, b, activeLoops, isUnconditional);
                    }
                };

                auto handleFlatSegment = [&](std::size_t sBegin, std::size_t sEnd,
                                             const std::vector<detail::ActiveResetLoop>& activeLoops,
                                             bool isUnconditional,
                                             std::set<std::string>& loopVars) {
                    scanAssignments(sBegin, sEnd, loopVars, [&](const AssignmentSite& site) {
                        const auto seg = site.segmentBegin;
                        const auto at = site.op;
                        auto lhsStart = at;
                        if (lhsStart > seg && tokens[lhsStart - 1].text == "}") {
                            int cDepth = 1;
                            --lhsStart;
                            while (lhsStart > seg && cDepth > 0) {
                                --lhsStart;
                                if (tokens[lhsStart].text == "}") ++cDepth;
                                else if (tokens[lhsStart].text == "{") --cDepth;
                            }
                            if (cDepth == 0) parseLhsRange(lhsStart, at, 0, activeLoops, isUnconditional);
                        } else if (const auto tgt = simpleAssignmentTarget(tokens, seg, at)) {
                            const auto& tname = tokens[*tgt].text;
                            if (!loopVars.contains(tname) || !site.isBlocking) {
                                parseLhsRange(*tgt, at, 0, activeLoops, isUnconditional);
                            }
                        }
                    });
                };

                if (!isResetBranch) {
                    std::set<std::string> dataLoopVars;
                    handleFlatSegment(segBegin, segEnd, {}, false, dataLoopVars);
                    return out;
                }

                // Structured statement walker for reset branch: tracks exact unconditional context & active static loops.
                std::set<std::string> resetLoopVars;
                std::vector<detail::ActiveResetLoop> activeLoops;
                std::function<void(std::size_t, std::size_t, bool, unsigned)> walkResetStmt =
                    [&](std::size_t cur, std::size_t limit, bool isUnconditional, unsigned depth) {
                    if (cur >= limit || depth > 48) return;
                    const auto& kw = tokens[cur].text;
                    if (kw == "begin") {
                        std::size_t child = cur + 1;
                        if (child + 1 < limit && tokens[child].text == ":" &&
                            tokens[child + 1].kind == parser::HdlTokenKind::Identifier) {
                            child += 2;
                        }
                        while (child < limit && tokens[child].text != "end") {
                            const auto next = statementEnd(tokens, child);
                            if (next <= child || next > limit) break;
                            walkResetStmt(child, next, isUnconditional, depth + 1);
                            child = next;
                        }
                        return;
                    }
                    if (kw == "for" && cur + 1 < limit && tokens[cur + 1].text == "(") {
                        const auto hClose = closeParen(tokens, cur + 1);
                        if (hClose >= limit) return;
                        // Record loop induction variable name so blocking updates to it are never treated as FF targets
                        for (auto h = cur + 2; h < hClose && tokens[h].text != ";"; ++h) {
                            if (tokens[h].kind == parser::HdlTokenKind::Identifier &&
                                h + 1 < hClose && tokens[h + 1].text == "=") {
                                resetLoopVars.insert(tokens[h].text);
                                break;
                            }
                        }
                        const auto bodyBegin = hClose + 1;
                        const auto bodyEnd = std::min(limit, statementEnd(tokens, bodyBegin));
                        if (bodyBegin >= bodyEnd) return;
                        if (isUnconditional) {
                            if (auto parsed = detail::parseStaticBoundedResetForHeader(
                                    tokens, cur, hClose, modInfo, index, activeLoops)) {
                                if (detail::resetForBodyIsHazardFree(tokens, bodyBegin, bodyEnd, parsed->varName)) {
                                    activeLoops.push_back(std::move(*parsed));
                                    walkResetStmt(bodyBegin, bodyEnd, true, depth + 1);
                                    activeLoops.pop_back();
                                    return;
                                }
                            }
                        }
                        walkResetStmt(bodyBegin, bodyEnd, false, depth + 1);
                        return;
                    }
                    if (kw == "if" && cur + 1 < limit && tokens[cur + 1].text == "(") {
                        const auto cClose = closeParen(tokens, cur + 1);
                        if (cClose >= limit) return;
                        const auto tBegin = cClose + 1;
                        const auto tEnd = std::min(limit, statementEnd(tokens, tBegin));
                        walkResetStmt(tBegin, tEnd, false, depth + 1);
                        if (tEnd < limit && tokens[tEnd].text == "else" && tEnd + 1 < limit) {
                            const auto eBegin = tEnd + 1;
                            const auto eEnd = std::min(limit, statementEnd(tokens, eBegin));
                            walkResetStmt(eBegin, eEnd, false, depth + 1);
                        }
                        return;
                    }
                    if (kw == "case" || kw == "casex" || kw == "casez" ||
                        kw == "while" || kw == "repeat" || kw == "forever") {
                        handleFlatSegment(cur, limit, activeLoops, false, resetLoopVars);
                        return;
                    }
                    handleFlatSegment(cur, limit, activeLoops, isUnconditional, resetLoopVars);
                };

                walkResetStmt(segBegin, segEnd, true, 0);
                return out;
            };

            std::map<std::string, BitTargetCov> resetCov;
            for (const auto& [rb, re] : asyncResetBranches) {
                for (auto& [rname, rcov] : collectBitCoverage(rb, re, /*isResetBranch=*/true)) {
                    auto& dst = resetCov[rname];
                    if (dst.token == 0) dst.token = rcov.token;
                    dst.whole = dst.whole || rcov.whole;
                    dst.hasDynamic = dst.hasDynamic || rcov.hasDynamic;
                    dst.hasPartialPackedOnUnpacked = dst.hasPartialPackedOnUnpacked || rcov.hasPartialPackedOnUnpacked;
                    dst.bits.insert(rcov.bits.begin(), rcov.bits.end());
                    dst.packedIntervals.insert(dst.packedIntervals.end(),
                        rcov.packedIntervals.begin(), rcov.packedIntervals.end());
                    dst.unpacked1dWholeIntervals.insert(dst.unpacked1dWholeIntervals.end(),
                        rcov.unpacked1dWholeIntervals.begin(), rcov.unpacked1dWholeIntervals.end());
                    dst.unpackedFullPackedIntervals.insert(dst.unpackedFullPackedIntervals.end(),
                        rcov.unpackedFullPackedIntervals.begin(), rcov.unpackedFullPackedIntervals.end());
                }
            }
            const auto dataCov = collectBitCoverage(syncBegin, syncEnd, /*isResetBranch=*/false);
            for (const auto& [name, dcov] : dataCov) {
                const auto rit = resetCov.find(name);
                if (rit == resetCov.end()) continue; // whole-unreset handled by native / R-6-1
                auto& rcov = rit->second;
                const detail::ResetRegDecl* decl = modInfo.lookupRegDecl(name, index);

                // Finalize symbolic interval union proofs for packed & unpacked declarations
                if (!rcov.whole && decl) {
                    if (decl->unpackedDims.size() == 1 && !decl->hasUnknownUnpackedDim &&
                        !rcov.unpacked1dWholeIntervals.empty()) {
                        if (detail::resetSymIntervalSetCoversRange(
                                rcov.unpacked1dWholeIntervals, decl->unpackedDims[0], modInfo)) {
                            rcov.whole = true;
                        }
                    }
                    if (!rcov.whole && !decl->unpackedDims.empty() && !decl->hasUnknownUnpackedDim &&
                        decl->packedDims.size() == 1 && !decl->hasUnknownPackedDim &&
                        !rcov.unpackedFullPackedIntervals.empty()) {
                        if (detail::resetSymIntervalSetCoversRange(
                                rcov.unpackedFullPackedIntervals, decl->packedDims[0], modInfo)) {
                            rcov.whole = true;
                        }
                    }
                    if (!rcov.whole && decl->unpackedDims.empty() && !decl->hasUnknownUnpackedDim &&
                        decl->packedDims.size() == 1 && !decl->hasUnknownPackedDim &&
                        !rcov.packedIntervals.empty()) {
                        if (detail::resetSymIntervalSetCoversRange(
                                rcov.packedIntervals, decl->packedDims[0], modInfo)) {
                            rcov.whole = true;
                        }
                    }
                }
                if (rcov.whole) continue;

                // Unpacked array not proven unconditionally completely covered
                if (decl && !decl->unpackedDims.empty()) {
                    if (rcov.hasPartialPackedOnUnpacked && decl->packedDims.size() == 1 &&
                        decl->packedDims[0].hasDefaultBounds &&
                        decl->packedDims[0].defaultHi - decl->packedDims[0].defaultLo <= 4096) {
                        std::set<long long> coveredPacked;
                        for (const auto& iv : rcov.unpackedFullPackedIntervals) {
                            if (iv.lo.isConcrete() && iv.hi.isConcrete() &&
                                iv.hi.constant >= iv.lo.constant &&
                                iv.hi.constant - iv.lo.constant <= 4096) {
                                for (long long b = iv.lo.constant; b <= iv.hi.constant; ++b) coveredPacked.insert(b);
                            }
                        }
                        std::vector<long long> missingPacked;
                        for (long long b = decl->packedDims[0].defaultLo; b <= decl->packedDims[0].defaultHi; ++b) {
                            if (!coveredPacked.contains(b)) missingPacked.push_back(b);
                        }
                        if (!missingPacked.empty() && !coveredPacked.empty()) {
                            std::string bitsText;
                            for (std::size_t mi = 0; mi < missingPacked.size(); ++mi) {
                                if (mi != 0) bitsText += ",";
                                bitsText += std::to_string(missingPacked[mi]);
                            }
                            emit(result, "GJB10157.7.1.2", source,
                                 tokens[dcov.token].line, 1,
                                 "触发器" + name + "部分位缺少异步复位(缺失位:" + bitsText + ")");
                            continue;
                        }
                    }
                    emit(result, "GJB10157.7.1.2", source,
                         tokens[dcov.token].line, 1,
                         "触发器" + name + "仅含动态索引复位，无法保证全位宽初值覆盖");
                    continue;
                }

                // Packed vector / scalar coverage verdict
                std::set<long long> requiredBits = dcov.bits;
                if (dcov.whole || dcov.hasDynamic) {
                    if (const auto regIt = modInfo.packedConcreteRanges.find(name);
                        regIt != modInfo.packedConcreteRanges.end()) {
                        for (long long b = regIt->second.first; b <= regIt->second.second; ++b)
                            requiredBits.insert(b);
                    }
                }
                std::vector<long long> missingBits;
                for (long long b : requiredBits) {
                    if (!rcov.bits.contains(b)) missingBits.push_back(b);
                }
                if (!missingBits.empty()) {
                    std::string bitsText;
                    for (std::size_t mi = 0; mi < missingBits.size(); ++mi) {
                        if (mi != 0) bitsText += ",";
                        bitsText += std::to_string(missingBits[mi]);
                    }
                    emit(result, "GJB10157.7.1.2", source,
                         tokens[dcov.token].line, 1,
                         "触发器" + name + "部分位缺少异步复位(缺失位:" + bitsText + ")");
                } else if (rcov.hasDynamic && rcov.bits.empty()) {
                    emit(result, "GJB10157.7.1.2", source,
                         tokens[dcov.token].line, 1,
                         "触发器" + name + "仅含动态索引复位，无法保证全位宽初值覆盖");
                }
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

        std::set<std::pair<std::size_t, std::string>> reported;
        const auto scanRhsForClock = [&](std::size_t lhsToken, std::size_t rhsBegin, std::size_t rhsEnd) {
            if (lhsToken < tokens.size() && clocks.contains(tokens[lhsToken].text)) return;
            for (auto cur = rhsBegin; cur < rhsEnd; ++cur) {
                if (tokens[cur].kind != parser::HdlTokenKind::Identifier) continue;
                if (cur > rhsBegin && tokens[cur - 1].text == ".") continue;
                if (cur + 1 < rhsEnd && tokens[cur + 1].text == "(") continue;
                if (!clocks.contains(tokens[cur].text)) continue;
                if (!reported.emplace(tokens[cur].line, tokens[cur].text).second) continue;
                emit(result, "GJB10157.6.1.2", source,
                     tokens[cur].line, 1,
                     "时钟" + tokens[cur].text + "驱动非时钟引脚.");
            }
        };

        // 1. Check continuous assignments (both `assign` and net declaration `wire x = ...`)
        for (const auto& assignment : detail::verilogContinuousAssignments(
                 tokens, module + 2, moduleEnd, source.content())) {
            const auto target = simpleAssignmentTarget(tokens, assignment.begin, assignment.equal);
            const std::size_t lhsTok = target.value_or(tokens.size());
            scanRhsForClock(lhsTok, assignment.equal + 1, assignment.end);
        }

        // 2. Check procedural assignments (both sequential and combinational always/always_ff/always_comb)
        for (auto index = module + 2; index < moduleEnd; ++index) {
            const auto& word = tokens[index].text;
            if (word != "always" && word != "always_ff" && word != "always_comb" && word != "always_latch")
                continue;
            auto body = index + 1;
            if (body < moduleEnd && tokens[body].text == "@") {
                ++body;
                if (body < moduleEnd && tokens[body].text == "(") {
                    const auto close = closeParen(tokens, body);
                    if (close >= moduleEnd) continue;
                    body = close + 1;
                } else if (body < moduleEnd && tokens[body].text == "*") {
                    ++body;
                } else if (body + 1 < moduleEnd) {
                    body += 2;
                }
            }
            if (body >= moduleEnd) continue;
            const auto end = statementEnd(tokens, body);
            if (end > moduleEnd) continue;

            int round = 0;
            for (auto op = body; op < end; ++op) {
                if (tokens[op].text == "(") { ++round; continue; }
                if (tokens[op].text == ")") { --round; continue; }
                if (round != 0 ||
                    (tokens[op].text != "=" && tokens[op].text != "<=")) continue;
                const auto target = simpleAssignmentTarget(tokens, body, op);
                if (!target) continue;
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
                scanRhsForClock(*target, op + 1, rhsEnd);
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

        for (const auto& assignment : detail::verilogContinuousAssignments(
                 tokens, module + 2, moduleEnd, source.content())) {
            const auto target = simpleAssignmentTarget(tokens, assignment.begin, assignment.equal);
            if (target && assignment.equal < assignment.end &&
                !nativeDirectIdentifierRhs(tokens, assignment.equal + 1, assignment.end)) {
                report(*target, "输出");
            }
        }

        for (auto index = module + 2; index < moduleEnd; ++index) {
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

namespace {

struct AsyncResetConstVal {
    std::uint64_t val{0};
    int width{32};
    bool isSigned{false};
    bool isFillAllOnes{false};
    bool isUnsizedDecimal{false};
    int msb{31};
    int lsb{0};
    bool descending{true};
    bool hasXZ{false};
};

std::uint64_t asyncResetMask(int w) {
    if (w <= 0 || w >= 64) return ~std::uint64_t{0};
    return (std::uint64_t{1} << w) - 1ULL;
}

std::int64_t asyncResetSignExtend(std::uint64_t v, int w) {
    if (w <= 0 || w >= 64) return static_cast<std::int64_t>(v);
    const std::uint64_t m = asyncResetMask(w);
    v &= m;
    const std::uint64_t sb = std::uint64_t{1} << (w - 1);
    if (v & sb) v |= ~m;
    return static_cast<std::int64_t>(v);
}

std::uint64_t asyncResetExtend(std::uint64_t v, int fromW, bool signExt, int toW) {
    const std::uint64_t masked = v & asyncResetMask(fromW);
    if (toW <= fromW) return masked & asyncResetMask(toW);
    if (signExt) return static_cast<std::uint64_t>(asyncResetSignExtend(masked, fromW)) & asyncResetMask(toW);
    return masked & asyncResetMask(toW);
}

struct AsyncResetRange {
    int msb{0};
    int lsb{0};
    bool descending{true};
    int width() const { return std::abs(msb - lsb) + 1; }
    int toPhysical(int logical) const { return descending ? (logical - lsb) : (lsb - logical); }
};

class AsyncResetConstEval {
public:
    AsyncResetConstEval(const std::vector<parser::HdlToken>& tokens,
                        const std::map<std::string, AsyncResetConstVal>& params)
        : tokens_(tokens), params_(params) {}

    [[nodiscard]] std::optional<AsyncResetConstVal> eval(std::size_t begin, std::size_t end, int depth = 0) const {
        if (begin >= end || depth > 32) return std::nullopt;
        std::size_t pos = begin;
        auto v = parseTernary(pos, end, depth + 1);
        if (!v || pos != end) return std::nullopt;
        return v;
    }

    static std::optional<AsyncResetConstVal> parseLiteral(const std::string& raw) {
        if (raw.empty()) return std::nullopt;
        std::string s;
        s.reserve(raw.size());
        for (char c : raw) {
            if (c != '_') s.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
        const auto tick = s.find('\'');
        if (tick == std::string::npos) {
            try {
                std::size_t idx = 0;
                const auto v = std::stoll(s, &idx, 10);
                if (idx == s.size()) {
                    return AsyncResetConstVal{static_cast<std::uint64_t>(v), 32, true, false, true, 31, 0, true, false};
                }
            } catch (...) {}
            return std::nullopt;
        }
        int width = 32;
        bool sized = false;
        if (tick > 0) {
            try {
                std::size_t idx = 0;
                const auto w = std::stoull(s.substr(0, tick), &idx, 10);
                if (idx != tick || w == 0 || w > 64) return std::nullopt;
                width = static_cast<int>(w);
                sized = true;
            } catch (...) { return std::nullopt; }
        }
        std::size_t p = tick + 1;
        if (p >= s.size()) return std::nullopt;
        if (tick == 0 && s.size() == 2) {
            if (s[1] == '0') return AsyncResetConstVal{0ULL, 1, false, false, false, 0, 0, true, false};
            if (s[1] == '1') return AsyncResetConstVal{~0ULL, 1, false, true, false, 0, 0, true, false};
            if (s[1] == 'x' || s[1] == 'z') {
                return AsyncResetConstVal{0ULL, 1, false, false, false, 0, 0, true, true};
            }
            return std::nullopt;
        }
        bool isSigned = false;
        if (s[p] == 's') { isSigned = true; ++p; }
        if (p >= s.size()) return std::nullopt;
        int base = 10;
        if (s[p] == 'b') base = 2;
        else if (s[p] == 'o') base = 8;
        else if (s[p] == 'd') base = 10;
        else if (s[p] == 'h') base = 16;
        else return std::nullopt;
        const auto digits = s.substr(p + 1);
        if (digits.empty()) return std::nullopt;
        for (char c : digits) {
            if (c == 'x' || c == 'z' || c == '?') {
                return AsyncResetConstVal{0ULL, width, isSigned, false, false, width - 1, 0, true, true};
            }
        }
        try {
            std::size_t idx = 0;
            const auto uv = std::stoull(digits, &idx, base);
            if (idx != digits.size()) return std::nullopt;
            const std::uint64_t masked = sized ? (uv & asyncResetMask(width)) : uv;
            return AsyncResetConstVal{masked, width, isSigned, false, false, width - 1, 0, true, false};
        } catch (...) {}
        return std::nullopt;
    }

private:
    const std::vector<parser::HdlToken>& tokens_;
    const std::map<std::string, AsyncResetConstVal>& params_;

    static AsyncResetConstVal makeXZ() {
        AsyncResetConstVal v;
        v.hasXZ = true;
        return v;
    }

    std::optional<AsyncResetConstVal> parseTernary(std::size_t& pos, std::size_t end, int depth) const {
        if (depth > 48) return std::nullopt;
        auto cond = parseLogOr(pos, end, depth + 1);
        if (!cond) return std::nullopt;
        if (pos < end && tokens_[pos].text == "?") {
            ++pos;
            auto tv = parseTernary(pos, end, depth + 1);
            if (!tv || pos >= end || tokens_[pos].text != ":") return std::nullopt;
            ++pos;
            auto fv = parseTernary(pos, end, depth + 1);
            if (!fv) return std::nullopt;
            if (cond->hasXZ) return makeXZ();
            return (cond->val != 0) ? tv : fv;
        }
        return cond;
    }

    std::optional<AsyncResetConstVal> parseLogOr(std::size_t& pos, std::size_t end, int depth) const {
        auto lhs = parseLogAnd(pos, end, depth + 1);
        if (!lhs) return std::nullopt;
        while (pos < end && tokens_[pos].text == "||") {
            ++pos;
            auto rhs = parseLogAnd(pos, end, depth + 1);
            if (!rhs) return std::nullopt;
            if (lhs->hasXZ || rhs->hasXZ) lhs = makeXZ();
            else lhs = AsyncResetConstVal{(lhs->val != 0 || rhs->val != 0) ? 1ULL : 0ULL, 1, false, false, false, 0, 0, true, false};
        }
        return lhs;
    }

    std::optional<AsyncResetConstVal> parseLogAnd(std::size_t& pos, std::size_t end, int depth) const {
        auto lhs = parseBitOr(pos, end, depth + 1);
        if (!lhs) return std::nullopt;
        while (pos < end && tokens_[pos].text == "&&") {
            ++pos;
            auto rhs = parseBitOr(pos, end, depth + 1);
            if (!rhs) return std::nullopt;
            if (lhs->hasXZ || rhs->hasXZ) lhs = makeXZ();
            else lhs = AsyncResetConstVal{(lhs->val != 0 && rhs->val != 0) ? 1ULL : 0ULL, 1, false, false, false, 0, 0, true, false};
        }
        return lhs;
    }

    std::optional<AsyncResetConstVal> parseBitOr(std::size_t& pos, std::size_t end, int depth) const {
        auto lhs = parseBitXor(pos, end, depth + 1);
        if (!lhs) return std::nullopt;
        while (pos < end && tokens_[pos].text == "|") {
            ++pos;
            auto rhs = parseBitXor(pos, end, depth + 1);
            if (!rhs) return std::nullopt;
            if (lhs->hasXZ || rhs->hasXZ) { lhs = makeXZ(); continue; }
            const int w = std::max(lhs->width, rhs->width);
            const bool sg = lhs->isSigned && rhs->isSigned;
            const std::uint64_t lv = lhs->isFillAllOnes ? asyncResetMask(w) : asyncResetExtend(lhs->val, lhs->width, sg, w);
            const std::uint64_t rv = rhs->isFillAllOnes ? asyncResetMask(w) : asyncResetExtend(rhs->val, rhs->width, sg, w);
            lhs = AsyncResetConstVal{(lv | rv) & asyncResetMask(w), w, sg, false, false, w - 1, 0, true, false};
        }
        return lhs;
    }

    std::optional<AsyncResetConstVal> parseBitXor(std::size_t& pos, std::size_t end, int depth) const {
        auto lhs = parseBitAnd(pos, end, depth + 1);
        if (!lhs) return std::nullopt;
        while (pos < end && (tokens_[pos].text == "^" || tokens_[pos].text == "^~" || tokens_[pos].text == "~^")) {
            const bool xnor = (tokens_[pos].text != "^");
            ++pos;
            auto rhs = parseBitAnd(pos, end, depth + 1);
            if (!rhs) return std::nullopt;
            if (lhs->hasXZ || rhs->hasXZ) { lhs = makeXZ(); continue; }
            const int w = std::max(lhs->width, rhs->width);
            const bool sg = lhs->isSigned && rhs->isSigned;
            const std::uint64_t lv = lhs->isFillAllOnes ? asyncResetMask(w) : asyncResetExtend(lhs->val, lhs->width, sg, w);
            const std::uint64_t rv = rhs->isFillAllOnes ? asyncResetMask(w) : asyncResetExtend(rhs->val, rhs->width, sg, w);
            const std::uint64_t res = xnor ? ~(lv ^ rv) : (lv ^ rv);
            lhs = AsyncResetConstVal{res & asyncResetMask(w), w, sg, false, false, w - 1, 0, true, false};
        }
        return lhs;
    }

    std::optional<AsyncResetConstVal> parseBitAnd(std::size_t& pos, std::size_t end, int depth) const {
        auto lhs = parseEq(pos, end, depth + 1);
        if (!lhs) return std::nullopt;
        while (pos < end && tokens_[pos].text == "&") {
            ++pos;
            auto rhs = parseEq(pos, end, depth + 1);
            if (!rhs) return std::nullopt;
            if (lhs->hasXZ || rhs->hasXZ) { lhs = makeXZ(); continue; }
            const int w = std::max(lhs->width, rhs->width);
            const bool sg = lhs->isSigned && rhs->isSigned;
            const std::uint64_t lv = lhs->isFillAllOnes ? asyncResetMask(w) : asyncResetExtend(lhs->val, lhs->width, sg, w);
            const std::uint64_t rv = rhs->isFillAllOnes ? asyncResetMask(w) : asyncResetExtend(rhs->val, rhs->width, sg, w);
            lhs = AsyncResetConstVal{(lv & rv) & asyncResetMask(w), w, sg, false, false, w - 1, 0, true, false};
        }
        return lhs;
    }

    std::optional<AsyncResetConstVal> parseEq(std::size_t& pos, std::size_t end, int depth) const {
        auto lhs = parseRel(pos, end, depth + 1);
        if (!lhs) return std::nullopt;
        while (pos < end && (tokens_[pos].text == "==" || tokens_[pos].text == "!=" ||
                             tokens_[pos].text == "===" || tokens_[pos].text == "!==")) {
            const bool isEq = (tokens_[pos].text == "==" || tokens_[pos].text == "===");
            ++pos;
            auto rhs = parseRel(pos, end, depth + 1);
            if (!rhs) return std::nullopt;
            if (lhs->hasXZ || rhs->hasXZ) { lhs = makeXZ(); continue; }
            const int w = std::max(lhs->width, rhs->width);
            const bool sg = lhs->isSigned && rhs->isSigned;
            const std::uint64_t lv = lhs->isFillAllOnes ? asyncResetMask(w) : asyncResetExtend(lhs->val, lhs->width, sg, w);
            const std::uint64_t rv = rhs->isFillAllOnes ? asyncResetMask(w) : asyncResetExtend(rhs->val, rhs->width, sg, w);
            const bool eq = (lv == rv);
            lhs = AsyncResetConstVal{(isEq ? eq : !eq) ? 1ULL : 0ULL, 1, false, false, false, 0, 0, true, false};
        }
        return lhs;
    }

    std::optional<AsyncResetConstVal> parseRel(std::size_t& pos, std::size_t end, int depth) const {
        auto lhs = parseShift(pos, end, depth + 1);
        if (!lhs) return std::nullopt;
        while (pos < end && (tokens_[pos].text == "<" || tokens_[pos].text == "<=" ||
                             tokens_[pos].text == ">" || tokens_[pos].text == ">=")) {
            const auto op = tokens_[pos].text;
            ++pos;
            auto rhs = parseShift(pos, end, depth + 1);
            if (!rhs) return std::nullopt;
            if (lhs->hasXZ || rhs->hasXZ) { lhs = makeXZ(); continue; }
            const int w = std::max(lhs->width, rhs->width);
            const bool sg = lhs->isSigned && rhs->isSigned;
            const std::uint64_t lv = lhs->isFillAllOnes ? asyncResetMask(w) : asyncResetExtend(lhs->val, lhs->width, sg, w);
            const std::uint64_t rv = rhs->isFillAllOnes ? asyncResetMask(w) : asyncResetExtend(rhs->val, rhs->width, sg, w);
            bool res = false;
            if (sg) {
                const auto sl = asyncResetSignExtend(lv, w), sr = asyncResetSignExtend(rv, w);
                if (op == "<") res = sl < sr; else if (op == "<=") res = sl <= sr;
                else if (op == ">") res = sl > sr; else res = sl >= sr;
            } else {
                if (op == "<") res = lv < rv; else if (op == "<=") res = lv <= rv;
                else if (op == ">") res = lv > rv; else res = lv >= rv;
            }
            lhs = AsyncResetConstVal{res ? 1ULL : 0ULL, 1, false, false, false, 0, 0, true, false};
        }
        return lhs;
    }

    std::optional<AsyncResetConstVal> parseShift(std::size_t& pos, std::size_t end, int depth) const {
        auto lhs = parseAdd(pos, end, depth + 1);
        if (!lhs) return std::nullopt;
        while (pos < end && (tokens_[pos].text == "<<" || tokens_[pos].text == ">>" ||
                             tokens_[pos].text == "<<<" || tokens_[pos].text == ">>>")) {
            const auto op = tokens_[pos].text;
            ++pos;
            auto rhs = parseAdd(pos, end, depth + 1);
            if (!rhs) return std::nullopt;
            if (lhs->hasXZ || rhs->hasXZ) { lhs = makeXZ(); continue; }
            const int w = lhs->width;
            const std::uint64_t sh = rhs->val & asyncResetMask(rhs->width);
            std::uint64_t out = 0;
            if (op == "<<" || op == "<<<") {
                out = (sh >= static_cast<std::uint64_t>(w)) ? 0ULL : ((lhs->val << sh) & asyncResetMask(w));
            } else if (op == ">>" || !lhs->isSigned) {
                out = (sh >= static_cast<std::uint64_t>(w)) ? 0ULL : ((lhs->val & asyncResetMask(w)) >> sh);
            } else {
                const std::int64_t sv = asyncResetSignExtend(lhs->val, w);
                out = (sh >= static_cast<std::uint64_t>(w))
                    ? (sv < 0 ? asyncResetMask(w) : 0ULL)
                    : (static_cast<std::uint64_t>(sv >> sh) & asyncResetMask(w));
            }
            lhs = AsyncResetConstVal{out, w, lhs->isSigned, false, false, w - 1, 0, true, false};
        }
        return lhs;
    }

    std::optional<AsyncResetConstVal> parseAdd(std::size_t& pos, std::size_t end, int depth) const {
        auto lhs = parseMul(pos, end, depth + 1);
        if (!lhs) return std::nullopt;
        while (pos < end && (tokens_[pos].text == "+" || tokens_[pos].text == "-")) {
            const bool add = tokens_[pos].text == "+";
            ++pos;
            auto rhs = parseMul(pos, end, depth + 1);
            if (!rhs) return std::nullopt;
            if (lhs->hasXZ || rhs->hasXZ) { lhs = makeXZ(); continue; }
            const int w = std::max(lhs->width, rhs->width);
            const bool sg = lhs->isSigned && rhs->isSigned;
            const std::uint64_t lv = lhs->isFillAllOnes ? asyncResetMask(w) : asyncResetExtend(lhs->val, lhs->width, sg, w);
            const std::uint64_t rv = rhs->isFillAllOnes ? asyncResetMask(w) : asyncResetExtend(rhs->val, rhs->width, sg, w);
            const std::uint64_t res = add ? (lv + rv) : (lv - rv);
            lhs = AsyncResetConstVal{res & asyncResetMask(w), w, sg, false, false, w - 1, 0, true, false};
        }
        return lhs;
    }

    std::optional<AsyncResetConstVal> parseMul(std::size_t& pos, std::size_t end, int depth) const {
        auto lhs = parseUnary(pos, end, depth + 1);
        if (!lhs) return std::nullopt;
        while (pos < end && (tokens_[pos].text == "*" || tokens_[pos].text == "/" || tokens_[pos].text == "%")) {
            const auto op = tokens_[pos].text;
            ++pos;
            auto rhs = parseUnary(pos, end, depth + 1);
            if (!rhs) return std::nullopt;
            if (lhs->hasXZ || rhs->hasXZ) { lhs = makeXZ(); continue; }
            const int w = std::max(lhs->width, rhs->width);
            const bool sg = lhs->isSigned && rhs->isSigned;
            const std::uint64_t lv = lhs->isFillAllOnes ? asyncResetMask(w) : asyncResetExtend(lhs->val, lhs->width, sg, w);
            const std::uint64_t rv = rhs->isFillAllOnes ? asyncResetMask(w) : asyncResetExtend(rhs->val, rhs->width, sg, w);
            if ((op == "/" || op == "%") && rv == 0) return std::nullopt;
            std::uint64_t res = 0;
            if (op == "*") res = lv * rv;
            else if (sg) {
                const auto sl = asyncResetSignExtend(lv, w), sr = asyncResetSignExtend(rv, w);
                res = static_cast<std::uint64_t>(op == "/" ? (sl / sr) : (sl % sr));
            } else {
                res = (op == "/") ? (lv / rv) : (lv % rv);
            }
            lhs = AsyncResetConstVal{res & asyncResetMask(w), w, sg, false, false, w - 1, 0, true, false};
        }
        return lhs;
    }

    std::optional<AsyncResetConstVal> parseUnary(std::size_t& pos, std::size_t end, int depth) const {
        if (pos >= end) return std::nullopt;
        const auto& t = tokens_[pos].text;
        if (t == "+" || t == "-" || t == "~" || t == "!" ||
            t == "&" || t == "~&" || t == "|" || t == "~|" ||
            t == "^" || t == "~^" || t == "^~") {
            ++pos;
            auto v = parseUnary(pos, end, depth + 1);
            if (!v) return std::nullopt;
            if (v->hasXZ) return makeXZ();
            const std::uint64_t m = asyncResetMask(v->width);
            const std::uint64_t bits = v->isFillAllOnes ? m : (v->val & m);
            if (t == "+") return v;
            if (t == "-") return AsyncResetConstVal{(0ULL - bits) & m, v->width, v->isSigned, false, v->isUnsizedDecimal, v->width - 1, 0, true, false};
            if (t == "~") return AsyncResetConstVal{(~bits) & m, v->width, v->isSigned, false, false, v->width - 1, 0, true, false};
            if (t == "!") return AsyncResetConstVal{bits == 0 ? 1ULL : 0ULL, 1, false, false, false, 0, 0, true, false};
            std::uint64_t bit = 0;
            if (t == "&") bit = (bits == m) ? 1ULL : 0ULL;
            else if (t == "~&") bit = (bits != m) ? 1ULL : 0ULL;
            else if (t == "|") bit = (bits != 0) ? 1ULL : 0ULL;
            else if (t == "~|") bit = (bits == 0) ? 1ULL : 0ULL;
            else {
                std::uint64_t par = 0;
                for (std::uint64_t x = bits; x != 0; x &= (x - 1)) par ^= 1ULL;
                bit = (t == "^") ? par : (par ^ 1ULL);
            }
            return AsyncResetConstVal{bit, 1, false, false, false, 0, 0, true, false};
        }
        return parsePrimary(pos, end, depth + 1);
    }

    std::optional<AsyncResetConstVal> applyPostfixSlices(AsyncResetConstVal resolved,
                                                         std::size_t& pos, std::size_t end, int depth) const {
        while (pos < end && tokens_[pos].text == "[") {
            ++pos;
            auto first = parseTernary(pos, end, depth + 1);
            if (!first || first->hasXZ) return std::nullopt;
            const std::int64_t fVal = asyncResetSignExtend(first->val, first->width);
            if (pos < end && tokens_[pos].text == "]") {
                ++pos;
                if (resolved.hasXZ) return makeXZ();
                const std::int64_t phys = resolved.descending ? (fVal - resolved.lsb) : (resolved.lsb - fVal);
                if (phys < 0 || phys >= 64) return std::nullopt;
                const std::uint64_t src = resolved.isFillAllOnes ? asyncResetMask(resolved.width) : resolved.val;
                const std::uint64_t bit = (src >> static_cast<unsigned>(phys)) & 1ULL;
                resolved = AsyncResetConstVal{bit, 1, false, false, false, 0, 0, true, false};
                continue;
            }
            int partMode = 0; // 1 = ':', 2 = '+:', 3 = '-:'
            if (pos < end && tokens_[pos].text == ":") { partMode = 1; ++pos; }
            else if (pos < end && tokens_[pos].text == "+:") { partMode = 2; ++pos; }
            else if (pos < end && tokens_[pos].text == "-:") { partMode = 3; ++pos; }
            else if (pos + 1 < end && tokens_[pos].text == "+" && tokens_[pos + 1].text == ":") { partMode = 2; pos += 2; }
            else if (pos + 1 < end && tokens_[pos].text == "-" && tokens_[pos + 1].text == ":") { partMode = 3; pos += 2; }
            else return std::nullopt;
            auto second = parseTernary(pos, end, depth + 1);
            if (!second || second->hasXZ || pos >= end || tokens_[pos].text != "]") return std::nullopt;
            ++pos;
            if (resolved.hasXZ) return makeXZ();
            const std::int64_t sVal = asyncResetSignExtend(second->val, second->width);
            std::int64_t loLog = 0, hiLog = 0;
            if (partMode == 1) {
                loLog = std::min(fVal, sVal);
                hiLog = std::max(fVal, sVal);
            } else if (partMode == 2) {
                if (sVal <= 0 || sVal > 64) return std::nullopt;
                loLog = fVal;
                hiLog = fVal + sVal - 1;
            } else {
                if (sVal <= 0 || sVal > 64) return std::nullopt;
                hiLog = fVal;
                loLog = fVal - sVal + 1;
            }
            const std::int64_t p0 = resolved.descending ? (loLog - resolved.lsb) : (resolved.lsb - hiLog);
            const std::int64_t w = hiLog - loLog + 1;
            if (p0 < 0 || w <= 0 || p0 + w > 64) return std::nullopt;
            const std::uint64_t src = resolved.isFillAllOnes ? asyncResetMask(resolved.width) : resolved.val;
            const std::uint64_t sub = (src >> static_cast<unsigned>(p0)) & asyncResetMask(static_cast<int>(w));
            resolved = AsyncResetConstVal{sub, static_cast<int>(w), false, false, false, static_cast<int>(w) - 1, 0, true, false};
        }
        return resolved;
    }

    std::optional<AsyncResetConstVal> parsePrimary(std::size_t& pos, std::size_t end, int depth) const {
        if (pos >= end || depth > 48) return std::nullopt;
        const auto& tok = tokens_[pos];
        if (tok.text == "(") {
            ++pos;
            auto v = parseTernary(pos, end, depth + 1);
            if (!v || pos >= end || tokens_[pos].text != ")") return std::nullopt;
            ++pos;
            return applyPostfixSlices(*v, pos, end, depth + 1);
        }
        if (tok.text == "{") {
            ++pos;
            auto first = parseTernary(pos, end, depth + 1);
            if (!first) return std::nullopt;
            if (pos < end && tokens_[pos].text == "{") {
                if (first->hasXZ) return std::nullopt;
                const auto rep = asyncResetSignExtend(first->val, first->width);
                if (rep <= 0 || rep > 64) return std::nullopt;
                ++pos;
                std::vector<AsyncResetConstVal> items;
                while (pos < end) {
                    auto it = parseTernary(pos, end, depth + 1);
                    if (!it) return std::nullopt;
                    items.push_back(*it);
                    if (pos < end && tokens_[pos].text == ",") { ++pos; continue; }
                    break;
                }
                if (pos >= end || tokens_[pos].text != "}") return std::nullopt;
                ++pos;
                if (pos >= end || tokens_[pos].text != "}") return std::nullopt;
                ++pos;
                std::uint64_t chunk = 0;
                int chunkW = 0;
                bool anyXZ = false;
                for (const auto& iv : items) {
                    if (iv.hasXZ) anyXZ = true;
                    if (chunkW + iv.width > 64) return std::nullopt;
                    const std::uint64_t m = asyncResetMask(iv.width);
                    const std::uint64_t b = iv.isFillAllOnes ? m : (iv.val & m);
                    chunk = (iv.width < 64) ? ((chunk << iv.width) | b) : b;
                    chunkW += iv.width;
                }
                if (anyXZ) return applyPostfixSlices(makeXZ(), pos, end, depth + 1);
                if (chunkW * rep > 64) return std::nullopt;
                std::uint64_t acc = 0;
                for (std::int64_t r = 0; r < rep; ++r) {
                    acc = (chunkW < 64) ? ((acc << chunkW) | chunk) : chunk;
                }
                const int totW = static_cast<int>(chunkW * rep);
                return applyPostfixSlices(AsyncResetConstVal{acc, totW, false, false, false, totW - 1, 0, true, false},
                                          pos, end, depth + 1);
            }
            std::vector<AsyncResetConstVal> items{*first};
            while (pos < end && tokens_[pos].text == ",") {
                ++pos;
                auto it = parseTernary(pos, end, depth + 1);
                if (!it) return std::nullopt;
                items.push_back(*it);
            }
            if (pos >= end || tokens_[pos].text != "}") return std::nullopt;
            ++pos;
            std::uint64_t acc = 0;
            int totW = 0;
            bool anyXZ = false;
            for (const auto& iv : items) {
                if (iv.hasXZ) anyXZ = true;
                if (totW + iv.width > 64) return std::nullopt;
                const std::uint64_t m = asyncResetMask(iv.width);
                const std::uint64_t b = iv.isFillAllOnes ? m : (iv.val & m);
                acc = (iv.width < 64) ? ((acc << iv.width) | b) : b;
                totW += iv.width;
            }
            if (anyXZ) return applyPostfixSlices(makeXZ(), pos, end, depth + 1);
            return applyPostfixSlices(AsyncResetConstVal{acc, totW, false, false, false, totW - 1, 0, true, false},
                                      pos, end, depth + 1);
        }
        if (tok.kind == parser::HdlTokenKind::Number) {
            ++pos;
            auto lit = parseLiteral(tok.text);
            if (!lit) return std::nullopt;
            return applyPostfixSlices(*lit, pos, end, depth + 1);
        }
        if (tok.kind == parser::HdlTokenKind::Identifier) {
            const std::string name = tok.text;
            ++pos;
            if ((name == "$signed" || name == "$unsigned" || name == "$clog2") &&
                pos < end && tokens_[pos].text == "(") {
                ++pos;
                auto arg = parseTernary(pos, end, depth + 1);
                if (!arg || pos >= end || tokens_[pos].text != ")") return std::nullopt;
                ++pos;
                if (arg->hasXZ) return applyPostfixSlices(makeXZ(), pos, end, depth + 1);
                if (name == "$signed") { arg->isSigned = true; return applyPostfixSlices(*arg, pos, end, depth + 1); }
                if (name == "$unsigned") { arg->isSigned = false; return applyPostfixSlices(*arg, pos, end, depth + 1); }
                const std::int64_t n = asyncResetSignExtend(arg->val, arg->width);
                if (n <= 0) return std::nullopt;
                std::uint64_t v = static_cast<std::uint64_t>(n - 1);
                std::uint64_t bits = 0;
                while (v > 0) { ++bits; v >>= 1; }
                return applyPostfixSlices(AsyncResetConstVal{bits, 32, true, false, false, 31, 0, true, false},
                                          pos, end, depth + 1);
            }
            const auto pit = params_.find(name);
            if (pit == params_.end()) return std::nullopt;
            return applyPostfixSlices(pit->second, pos, end, depth + 1);
        }
        return std::nullopt;
    }
};

struct AsyncSignalRef {
    std::string baseName;
    std::string key; // "sig" or "sig[k]" or "sig[hi:lo]"
    std::optional<std::int64_t> bitIndex;
    std::size_t identToken{0};
};

std::optional<AsyncSignalRef> parseAsyncSignalRef(
    const std::vector<parser::HdlToken>& tokens,
    std::size_t begin, std::size_t end,
    const AsyncResetConstEval& constEval) {
    while (begin < end && tokens[begin].text == "(" && closeParen(tokens, begin) + 1 == end) {
        ++begin;
        --end;
    }
    if (begin >= end || tokens[begin].kind != parser::HdlTokenKind::Identifier) return std::nullopt;
    const std::string base = tokens[begin].text;
    if (begin + 1 == end) return AsyncSignalRef{base, base, std::nullopt, begin};
    if (tokens[begin + 1].text != "[") return std::nullopt;
    int bDepth = 0;
    std::size_t bClose = end;
    for (auto k = begin + 1; k < end; ++k) {
        if (tokens[k].text == "[") ++bDepth;
        else if (tokens[k].text == "]") { if (--bDepth == 0) { bClose = k; break; } }
    }
    if (bClose + 1 != end || bClose <= begin + 2) return std::nullopt;
    const std::size_t inA = begin + 2, inB = bClose;
    int nest = 0;
    std::optional<std::size_t> sepPos;
    std::string sepKind;
    for (auto k = inA; k < inB; ++k) {
        const auto& t = tokens[k].text;
        if (t == "(" || t == "[" || t == "{") { ++nest; continue; }
        if (t == ")" || t == "]" || t == "}") { --nest; continue; }
        if (nest != 0) continue;
        if (t == "+:" || t == "-:" || t == ":") { sepPos = k; sepKind = t; break; }
    }
    if (!sepPos) {
        const auto idx = constEval.eval(inA, inB);
        if (!idx || idx->hasXZ) return std::nullopt;
        const std::int64_t iv = asyncResetSignExtend(idx->val, idx->width);
        return AsyncSignalRef{base, base + "[" + std::to_string(iv) + "]", iv, begin};
    }
    std::size_t lhsEnd = *sepPos;
    if (sepKind == ":" && *sepPos > inA &&
        (tokens[*sepPos - 1].text == "+" || tokens[*sepPos - 1].text == "-")) {
        sepKind = tokens[*sepPos - 1].text + ":";
        lhsEnd = *sepPos - 1;
    }
    const auto lv = constEval.eval(inA, lhsEnd);
    const auto rv = constEval.eval(*sepPos + 1, inB);
    if (!lv || !rv || lv->hasXZ || rv->hasXZ) return std::nullopt;
    const std::int64_t l = asyncResetSignExtend(lv->val, lv->width);
    const std::int64_t r = asyncResetSignExtend(rv->val, rv->width);
    std::int64_t lo = 0, hi = 0;
    if (sepKind == ":") { lo = std::min(l, r); hi = std::max(l, r); }
    else if (sepKind == "+:" && r > 0) { lo = l; hi = l + r - 1; }
    else if (sepKind == "-:" && r > 0) { hi = l; lo = l - r + 1; }
    else return std::nullopt;
    if (lo == hi) return AsyncSignalRef{base, base + "[" + std::to_string(lo) + "]", lo, begin};
    return AsyncSignalRef{base, base + "[" + std::to_string(hi) + ":" + std::to_string(lo) + "]", std::nullopt, begin};
}

std::optional<std::pair<AsyncSignalRef, bool>> parseAsyncAliasExpr(
    const std::vector<parser::HdlToken>& tokens,
    std::size_t begin, std::size_t end,
    const AsyncResetConstEval& constEval) {
    while (begin < end && tokens[begin].text == "(" && closeParen(tokens, begin) + 1 == end) {
        ++begin;
        --end;
    }
    if (begin >= end) return std::nullopt;
    bool inverted = false;
    if (tokens[begin].text == "!" || tokens[begin].text == "~") {
        inverted = true;
        ++begin;
        while (begin < end && tokens[begin].text == "(" && closeParen(tokens, begin) + 1 == end) {
            ++begin;
            --end;
        }
        // Reject nested unary negation `!!x` / `~~x` as alias (matches native R-5-3/A-5-2 alias rule).
        if (begin < end && (tokens[begin].text == "!" || tokens[begin].text == "~")) return std::nullopt;
    }
    const auto ref = parseAsyncSignalRef(tokens, begin, end, constEval);
    if (!ref) return std::nullopt;
    return std::pair{*ref, inverted};
}

} // namespace

void checkCombinationalOutputUsedAsAsyncResetProject(
    AnalysisResult& result,
    const std::vector<ExpandedAsyncResetFile>& files) {
    if (files.empty()) return;

    struct ResetDriver {
        std::size_t targetToken{};
        std::string targetKey;
        std::string targetBase;
        std::optional<AsyncSignalRef> aliasSource;
        std::size_t rhsBegin{0};
        std::size_t rhsEnd{0};
        bool proceduralComb{false};
        std::size_t procId{0};
        std::size_t procBodyBegin{0};
        std::size_t procBodyEnd{0};
        bool gatePrimitive{false};
        std::string gateOp;
        std::vector<std::pair<std::size_t, std::size_t>> gateInputs;
    };

    struct PortConnInfo {
        std::string formal;
        std::size_t actualBegin{0};
        std::size_t actualEnd{0};
        std::size_t reportToken{0};
    };

    struct InstConnInfo {
        std::string targetModule;
        std::size_t instIndex{0};
        std::vector<PortConnInfo> conns;
    };

    struct ModuleModel {
        std::size_t fileIdx{0};
        std::string name;
        std::size_t moduleBegin{0};
        std::size_t moduleEnd{0};
        std::vector<parser::PortInfo> ports;
        std::map<std::string, parser::PortDirection> portDirs;
        std::map<std::string, AsyncResetConstVal> params;
        std::map<std::string, AsyncResetRange> signalRanges;
        std::set<std::string> asynchronousResets;
        std::set<std::string> sequentialTargets;
        std::map<std::string, std::vector<ResetDriver>> drivers;
        std::vector<InstConnInfo> instances;
    };

    std::vector<ModuleModel> modules;
    std::map<std::string, std::vector<std::size_t>> modulesByName;

    // Pass 1: Build per-module models (params, ranges, async resets, drivers, sequential targets).
    for (std::size_t fi = 0; fi < files.size(); ++fi) {
        const auto& f = files[fi];
        if (!f.source || !f.tokens) continue;
        const auto& tokens = *f.tokens;
        const auto& source = *f.source;

        for (const auto& unit : f.structure) {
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

            ModuleModel mod;
            mod.fileIdx = fi;
            mod.name = unit.name;
            mod.moduleBegin = module;
            mod.moduleEnd = moduleEnd;
            mod.ports = unit.ports;
            for (const auto& p : unit.ports) mod.portDirs[p.name] = p.direction;

            // 1A. Collect module parameter / localparam constant values AND declared [msb:lsb] ranges.
            for (auto i = module + 2; i < moduleEnd; ++i) {
                if (tokens[i].text != "parameter" && tokens[i].text != "localparam") continue;
                int depth = 0;
                bool hasDeclRange = false;
                AsyncResetRange declRange{31, 0, true};
                bool declSigned = false;
                bool declOneBit = false;
                for (auto c = i + 1; c < moduleEnd; ++c) {
                    const auto& t = tokens[c].text;
                    if (depth == 0 && (t == ";" || t == ")")) break;
                    if (depth == 0 && t == "signed") { declSigned = true; continue; }
                    if (depth == 0 && t == "unsigned") { declSigned = false; continue; }
                    if (depth == 0 && (t == "bit" || t == "logic")) { declOneBit = true; continue; }
                    if (depth == 0 && (t == "integer" || t == "int")) {
                        declSigned = true; declRange = {31, 0, true}; hasDeclRange = true; continue;
                    }
                    if (depth == 0 && t == "[") {
                        int bd = 0;
                        std::size_t bClose = moduleEnd, colonPos = moduleEnd;
                        for (auto k = c; k < moduleEnd; ++k) {
                            if (tokens[k].text == "[") ++bd;
                            else if (tokens[k].text == "]") { if (--bd == 0) { bClose = k; break; } }
                            else if (bd == 1 && tokens[k].text == ":" && colonPos == moduleEnd) colonPos = k;
                        }
                        if (bClose < moduleEnd && colonPos < bClose) {
                            AsyncResetConstEval ev(tokens, mod.params);
                            const auto lv = ev.eval(c + 1, colonPos);
                            const auto rv = ev.eval(colonPos + 1, bClose);
                            if (lv && rv && !lv->hasXZ && !rv->hasXZ) {
                                const int msb = static_cast<int>(asyncResetSignExtend(lv->val, lv->width));
                                const int lsb = static_cast<int>(asyncResetSignExtend(rv->val, rv->width));
                                const int w = std::abs(msb - lsb) + 1;
                                if (w > 0 && w <= 64) {
                                    declRange = {msb, lsb, msb >= lsb};
                                    hasDeclRange = true;
                                }
                            }
                            c = bClose;
                            continue;
                        }
                    }
                    if (t == "(" || t == "[" || t == "{") { ++depth; continue; }
                    if (t == ")" || t == "]" || t == "}") { --depth; continue; }
                    if (depth == 0 && t == "=" && c > i + 1 &&
                        tokens[c - 1].kind == parser::HdlTokenKind::Identifier) {
                        const std::string pName = tokens[c - 1].text;
                        auto vEnd = c + 1;
                        int vd = 0;
                        while (vEnd < moduleEnd) {
                            const auto& vt = tokens[vEnd].text;
                            if (vd == 0 && (vt == "," || vt == ";" || vt == ")")) break;
                            if (vt == "(" || vt == "[" || vt == "{") ++vd;
                            else if (vt == ")" || vt == "]" || vt == "}") --vd;
                            ++vEnd;
                        }
                        AsyncResetConstEval ev(tokens, mod.params);
                        if (auto v = ev.eval(c + 1, vEnd)) {
                            if (hasDeclRange) {
                                const int w = declRange.width();
                                v->width = w;
                                v->msb = declRange.msb;
                                v->lsb = declRange.lsb;
                                v->descending = declRange.descending;
                                v->isSigned = declSigned;
                                v->isUnsizedDecimal = false;
                                v->val &= asyncResetMask(w);
                            } else if (declOneBit) {
                                v->width = 1; v->msb = 0; v->lsb = 0; v->descending = true;
                                v->isSigned = declSigned; v->isUnsizedDecimal = false;
                                v->val &= 1ULL;
                            }
                            mod.params[pName] = *v;
                        }
                        c = vEnd > c ? vEnd - 1 : c;
                    }
                }
            }

            AsyncResetConstEval constEval(tokens, mod.params);

            // 1B. Collect vector signal ranges `[msb:lsb]` for bit-select / concatenation resolution.
            {
                static const std::set<std::string_view> sigDeclKws{
                    "input", "output", "inout", "wire", "reg", "logic", "bit", "tri"
                };
                static const std::set<std::string_view> sigSkipKws{
                    "input", "output", "inout", "wire", "reg", "logic", "bit", "tri",
                    "signed", "unsigned", "var"
                };
                for (auto i = module + 2; i < moduleEnd; ++i) {
                    if (!sigDeclKws.contains(tokens[i].text)) continue;
                    auto k = i + 1;
                    AsyncResetRange rng{0, 0, true};
                    bool hasRng = false;
                    while (k < moduleEnd) {
                        const auto& tk = tokens[k].text;
                        if (tk == "wire" || tk == "reg" || tk == "logic" || tk == "bit" ||
                            tk == "signed" || tk == "unsigned" || tk == "var") { ++k; continue; }
                        if (tk == "[") {
                            int bd = 0;
                            std::size_t bClose = moduleEnd, colonPos = moduleEnd;
                            for (auto j = k; j < moduleEnd; ++j) {
                                if (tokens[j].text == "[") ++bd;
                                else if (tokens[j].text == "]") { if (--bd == 0) { bClose = j; break; } }
                                else if (bd == 1 && tokens[j].text == ":" && colonPos == moduleEnd) colonPos = j;
                            }
                            if (bClose < moduleEnd && colonPos < bClose) {
                                const auto lv = constEval.eval(k + 1, colonPos);
                                const auto rv = constEval.eval(colonPos + 1, bClose);
                                if (lv && rv && !lv->hasXZ && !rv->hasXZ) {
                                    const int msb = static_cast<int>(asyncResetSignExtend(lv->val, lv->width));
                                    const int lsb = static_cast<int>(asyncResetSignExtend(rv->val, rv->width));
                                    if (std::abs(msb - lsb) + 1 <= 64) {
                                        rng = {msb, lsb, msb >= lsb};
                                        hasRng = true;
                                    }
                                }
                                k = bClose + 1;
                                continue;
                            }
                        }
                        break;
                    }
                    int d = 0;
                    bool inInit = false;
                    for (; k < moduleEnd; ++k) {
                        const auto& tk = tokens[k].text;
                        if (d == 0 && (tk == ";" || tk == ")")) break;
                        if (d == 0 && (tk == "input" || tk == "output" || tk == "inout")) { --k; break; }
                        if (tk == "(" || tk == "[" || tk == "{") { ++d; continue; }
                        if (tk == ")" || tk == "]" || tk == "}") { --d; continue; }
                        if (d != 0) continue;
                        if (tk == "=") { inInit = true; continue; }
                        if (tk == ",") { inInit = false; continue; }
                        if (!inInit && tokens[k].kind == parser::HdlTokenKind::Identifier && !sigSkipKws.contains(tk)) {
                            if (hasRng) mod.signalRanges[tk] = rng;
                            else mod.signalRanges.try_emplace(tk, AsyncResetRange{0, 0, true});
                        }
                    }
                    i = k;
                }
            }

            // Helper: evaluate whether a single condition atom tests a 1-bit signal ref `sig` for activeHigh/Low.
            // Uses exact IEEE 1800 2-state truth evaluation over sig in {0, 1} and rejects 4-state x/z literals!
            auto parseConditionAtom = [&](std::size_t a, std::size_t b)
                -> std::optional<std::pair<AsyncSignalRef, bool>> {
                while (a < b && tokens[a].text == "(" && closeParen(tokens, a) + 1 == b) { ++a; --b; }
                if (a >= b) return std::nullopt;
                if (const auto ref = parseAsyncSignalRef(tokens, a, b, constEval)) {
                    if (!mod.params.contains(ref->baseName)) return std::pair{*ref, true};
                }
                if (tokens[a].text == "!" || tokens[a].text == "~") {
                    if (const auto ref = parseAsyncSignalRef(tokens, a + 1, b, constEval)) {
                        if (!mod.params.contains(ref->baseName)) return std::pair{*ref, false};
                    }
                }
                // Locate top-level comparison operator: ==, !=, ===, !==, ==?, !=?
                int d = 0;
                std::optional<std::size_t> cmpPos;
                std::size_t rhsStart = b;
                bool isEq = true;
                for (auto k = a; k < b; ++k) {
                    const auto& tk = tokens[k].text;
                    if (tk == "(" || tk == "[" || tk == "{") { ++d; continue; }
                    if (tk == ")" || tk == "]" || tk == "}") { --d; continue; }
                    if (d != 0) continue;
                    if (tk == "===" || tk == "!==" || tk == "==" || tk == "!=" || tk == "==?" || tk == "!=?") {
                        cmpPos = k; rhsStart = k + 1;
                        isEq = (tk == "==" || tk == "===" || tk == "==?");
                        break;
                    }
                    if (tk == "=" && k + 2 < b && tokens[k + 1].text == "=" && (tokens[k + 2].text == "=" || tokens[k + 2].text == "?")) {
                        cmpPos = k; rhsStart = k + 3; isEq = true; break;
                    }
                    if (tk == "!" && k + 2 < b && tokens[k + 1].text == "=" && (tokens[k + 2].text == "=" || tokens[k + 2].text == "?")) {
                        cmpPos = k; rhsStart = k + 3; isEq = false; break;
                    }
                    if (tk == "=" && k + 1 < b && tokens[k + 1].text == "=") {
                        cmpPos = k; rhsStart = k + 2; isEq = true; break;
                    }
                    if (tk == "!" && k + 1 < b && tokens[k + 1].text == "=") {
                        cmpPos = k; rhsStart = k + 2; isEq = false; break;
                    }
                }
                if (!cmpPos || rhsStart >= b) return std::nullopt;
                auto la = a, lb = *cmpPos;
                while (la < lb && tokens[la].text == "(" && closeParen(tokens, la) + 1 == lb) { ++la; --lb; }
                auto ra = rhsStart, rb = b;
                while (ra < rb && tokens[ra].text == "(" && closeParen(tokens, ra) + 1 == rb) { ++ra; --rb; }

                enum class UnaryWrap { None, LogNot, BitNot };
                auto tryParseSigSide = [&](std::size_t sa, std::size_t sb)
                    -> std::optional<std::pair<AsyncSignalRef, UnaryWrap>> {
                    while (sa < sb && tokens[sa].text == "(" && closeParen(tokens, sa) + 1 == sb) { ++sa; --sb; }
                    if (sa >= sb) return std::nullopt;
                    if (const auto r = parseAsyncSignalRef(tokens, sa, sb, constEval)) {
                        if (!mod.params.contains(r->baseName)) return std::pair{*r, UnaryWrap::None};
                    }
                    if (tokens[sa].text == "!" || tokens[sa].text == "~") {
                        const UnaryWrap uw = (tokens[sa].text == "!") ? UnaryWrap::LogNot : UnaryWrap::BitNot;
                        if (const auto r = parseAsyncSignalRef(tokens, sa + 1, sb, constEval)) {
                            if (!mod.params.contains(r->baseName)) return std::pair{*r, uw};
                        }
                    }
                    return std::nullopt;
                };

                auto matchSide = [&](std::size_t sigA, std::size_t sigB, std::size_t cA, std::size_t cB)
                    -> std::optional<std::pair<AsyncSignalRef, bool>> {
                    const auto sigSide = tryParseSigSide(sigA, sigB);
                    if (!sigSide) return std::nullopt;
                    const auto cVal = constEval.eval(cA, cB);
                    if (!cVal || cVal->hasXZ) return std::nullopt;
                    const int opW = cVal->isFillAllOnes ? 1 : std::max(1, cVal->width);
                    const std::uint64_t mask = asyncResetMask(opW);
                    const std::uint64_t cBits = cVal->isFillAllOnes ? mask : (cVal->val & mask);

                    auto evalForBit = [&](std::uint64_t sBit) -> bool {
                        std::uint64_t lhsBits = sBit;
                        if (sigSide->second == UnaryWrap::LogNot) lhsBits = (sBit == 0 ? 1ULL : 0ULL);
                        else if (sigSide->second == UnaryWrap::BitNot) lhsBits = (~sBit) & mask;
                        const bool eq = ((lhsBits & mask) == cBits);
                        return isEq ? eq : !eq;
                    };
                    const bool t0 = evalForBit(0ULL);
                    const bool t1 = evalForBit(1ULL);
                    if (t0 == t1) return std::nullopt; // always true or always false -> not a valid reset polarity check!
                    return std::pair{sigSide->first, t1};
                };

                if (auto res = matchSide(la, lb, ra, rb)) return res;
                return matchSide(ra, rb, la, lb);
            };

            // Helper: classify whether a statement block assigns ONLY constants (reset branch) vs runtime data.
            auto analyzeBranchAssignKind = [&](std::size_t sBegin, std::size_t sEnd) -> std::pair<bool, bool> {
                // Returns {hasAnyAssign, allConstRhs}
                bool hasAssign = false;
                bool allConst = true;
                int par = 0;
                for (auto k = sBegin; k < sEnd; ++k) {
                    const auto& tk = tokens[k].text;
                    if (tk == "(") { ++par; continue; }
                    if (tk == ")") { if (par > 0) --par; continue; }
                    if (par != 0) continue;
                    if (tk == "=" || tk == "<=") {
                        auto rEnd = k + 1;
                        int rd = 0;
                        while (rEnd < sEnd) {
                            const auto& rt = tokens[rEnd].text;
                            if (rd == 0 && rt == ";") break;
                            if (rt == "(" || rt == "[" || rt == "{") ++rd;
                            else if (rt == ")" || rt == "]" || rt == "}") --rd;
                            ++rEnd;
                        }
                        if (k + 1 < rEnd) {
                            hasAssign = true;
                            const auto cv = constEval.eval(k + 1, rEnd);
                            if (!cv) allConst = false;
                        }
                        k = rEnd;
                    }
                }
                return {hasAssign, allConst};
            };

            // 1C. Structurally collect asynchronous control signals & sequential write targets
            // directly from `always` / `always_ff` processes (ZERO signal-name bias!).
            for (auto p = module + 2; p + 3 < moduleEnd; ++p) {
                if ((tokens[p].text != "always" && tokens[p].text != "always_ff") ||
                    tokens[p + 1].text != "@" || tokens[p + 2].text != "(") continue;
                const auto evEnd = closeParen(tokens, p + 2);
                if (evEnd >= moduleEnd) continue;

                std::map<std::string, bool> edges;
                for (auto k = p + 3; k + 1 < evEnd; ++k) {
                    if (tokens[k].text != "posedge" && tokens[k].text != "negedge") continue;
                    const bool isPos = (tokens[k].text == "posedge");
                    auto evStop = k + 1;
                    int d = 0;
                    for (; evStop < evEnd; ++evStop) {
                        const auto& tk = tokens[evStop].text;
                        if (d == 0 && (tk == "or" || tk == ",")) break;
                        if (tk == "(" || tk == "[" || tk == "{") ++d;
                        else if (tk == ")" || tk == "]" || tk == "}") --d;
                    }
                    if (const auto ref = parseAsyncSignalRef(tokens, k + 1, evStop, constEval)) {
                        edges[ref->key] = isPos;
                    }
                    k = evStop;
                }
                if (edges.empty()) continue;
                const auto pEnd = statementEnd(tokens, evEnd + 1);
                if (pEnd <= evEnd + 1 || pEnd > moduleEnd) continue;

                // Record sequential targets written in edge-triggered blocks (registered reset generators).
                {
                    auto seg = evEnd + 1;
                    int par = 0;
                    for (auto k = evEnd + 1; k < pEnd; ++k) {
                        const auto& tk = tokens[k].text;
                        if (tk == "(") { ++par; continue; }
                        if (tk == ")") { if (par > 0) --par; continue; }
                        if (tk == ";") { seg = k + 1; continue; }
                        if (par == 0 && (tk == "=" || tk == "<=")) {
                            if (const auto tgt = simpleAssignmentTarget(tokens, seg, k)) {
                                mod.sequentialTargets.insert(tokens[*tgt].text);
                                if (const auto ref = parseAsyncSignalRef(tokens, *tgt, k, constEval)) {
                                    mod.sequentialTargets.insert(ref->key);
                                }
                            }
                        }
                    }
                }

                // Single-edge process (`always @(posedge clk)`) has NO asynchronous reset (all conditions are sync!).
                if (edges.size() < 2) {
                    p = pEnd - 1;
                    continue;
                }

                auto cur = evEnd + 1;
                if (cur < pEnd && tokens[cur].text == "begin") {
                    ++cur;
                    if (cur + 1 < pEnd && tokens[cur].text == ":" &&
                        tokens[cur + 1].kind == parser::HdlTokenKind::Identifier) cur += 2;
                }
                while (cur < pEnd && (tokens[cur].text == "unique" || tokens[cur].text == "unique0" ||
                                      tokens[cur].text == "priority")) ++cur;

                while (cur + 2 < pEnd && tokens[cur].text == "if" && tokens[cur + 1].text == "(") {
                    const auto cClose = closeParen(tokens, cur + 1);
                    if (cClose >= pEnd) break;
                    const auto tEnd = statementEnd(tokens, cClose + 1);
                    if (tEnd > pEnd) break;

                    // Split condition on top-level `||` to handle compound async controls `if (!rst_a || !rst_b)`.
                    std::vector<std::pair<std::size_t, std::size_t>> orTerms;
                    {
                        auto ca = cur + 2, cb = cClose;
                        while (ca < cb && tokens[ca].text == "(" && closeParen(tokens, ca) + 1 == cb) { ++ca; --cb; }
                        int d = 0;
                        std::size_t start = ca;
                        for (auto k = ca; k < cb; ++k) {
                            const auto& tk = tokens[k].text;
                            if (tk == "(" || tk == "[" || tk == "{") { ++d; continue; }
                            if (tk == ")" || tk == "]" || tk == "}") { --d; continue; }
                            if (d == 0 && tk == "||") {
                                orTerms.emplace_back(start, k);
                                start = k + 1;
                            }
                        }
                        orTerms.emplace_back(start, cb);
                    }

                    bool matchedAnyEdgeInThisIf = false;
                    for (const auto& [ta, tb] : orTerms) {
                        // Also allow top-level `&&` term when one operand is a constant `1` or edge-listed signal,
                        // while rejecting dead `&& 1'b0`.
                        std::vector<std::pair<std::size_t, std::size_t>> andTerms;
                        {
                            auto aa = ta, ab = tb;
                            while (aa < ab && tokens[aa].text == "(" && closeParen(tokens, aa) + 1 == ab) { ++aa; --ab; }
                            int d = 0;
                            std::size_t start = aa;
                            for (auto k = aa; k < ab; ++k) {
                                const auto& tk = tokens[k].text;
                                if (tk == "(" || tk == "[" || tk == "{") { ++d; continue; }
                                if (tk == ")" || tk == "]" || tk == "}") { --d; continue; }
                                if (d == 0 && tk == "&&") {
                                    andTerms.emplace_back(start, k);
                                    start = k + 1;
                                }
                            }
                            andTerms.emplace_back(start, ab);
                        }
                        bool deadZero = false;
                        for (const auto& [fa, fb] : andTerms) {
                            if (const auto cv = constEval.eval(fa, fb)) {
                                if (!cv->hasXZ && !cv->isFillAllOnes && cv->val == 0) deadZero = true;
                            }
                        }
                        if (deadZero) continue;

                        for (const auto& [fa, fb] : andTerms) {
                            const auto cond = parseConditionAtom(fa, fb);
                            if (!cond) continue;
                            const auto eit = edges.find(cond->first.key);
                            if (eit == edges.end()) continue;
                            if (eit->second == cond->second) {
                                mod.asynchronousResets.insert(cond->first.key);
                                matchedAnyEdgeInThisIf = true;
                            } else if (orTerms.size() == 1 && andTerms.size() == 1 &&
                                       tEnd < pEnd && tokens[tEnd].text == "else" &&
                                       tEnd + 1 < pEnd && tokens[tEnd + 1].text != "if") {
                                // Reversed if/else form: `always @(posedge c or negedge wake) if (wake) q <= d; else q <= 1'b0;`
                                const auto eEnd = statementEnd(tokens, tEnd + 1);
                                if (eEnd <= pEnd) {
                                    const auto [tHas, tAllConst] = analyzeBranchAssignKind(cClose + 1, tEnd);
                                    const auto [eHas, eAllConst] = analyzeBranchAssignKind(tEnd + 1, eEnd);
                                    if (eHas && eAllConst && tHas && !tAllConst) {
                                        mod.asynchronousResets.insert(cond->first.key);
                                        matchedAnyEdgeInThisIf = true;
                                    }
                                }
                            }
                        }
                    }

                    // Once an `if` branch does not match any edge in the sensitivity list,
                    // we have entered the clocked synchronous region -> STOP!
                    if (!matchedAnyEdgeInThisIf) break;

                    if (tEnd < pEnd && tokens[tEnd].text == "else") {
                        auto nxt = tEnd + 1;
                        while (nxt < pEnd && (tokens[nxt].text == "unique" || tokens[nxt].text == "unique0" ||
                                              tokens[nxt].text == "priority")) ++nxt;
                        if (nxt < pEnd && tokens[nxt].text == "if") {
                            cur = nxt;
                            continue;
                        }
                    }
                    break;
                }
                p = pEnd - 1;
            }

            // 1D. Collect continuous assignments (`assign` and `wire x = ...`) keyed by canonical SignalRef!
            for (const auto& assignment : detail::verilogContinuousAssignments(
                     tokens, module + 2, moduleEnd, source.content())) {
                if (assignment.equal >= assignment.end) continue;
                const auto lhsRef = parseAsyncSignalRef(tokens, assignment.begin, assignment.equal, constEval);
                if (!lhsRef) continue;
                std::optional<AsyncSignalRef> aliasSrc;
                if (const auto al = parseAsyncAliasExpr(tokens, assignment.equal + 1, assignment.end, constEval)) {
                    if (!mod.params.contains(al->first.baseName)) aliasSrc = al->first;
                }
                mod.drivers[lhsRef->key].push_back(
                    {lhsRef->identToken, lhsRef->key, lhsRef->baseName, aliasSrc,
                     assignment.equal + 1, assignment.end, false, 0, 0, 0, false, {}, {}});
            }

            // 1E. Collect Verilog gate primitives (`buf`, `not`, `and`, `nand`, `or`, `nor`, `xor`, `xnor`).
            {
                static const std::set<std::string_view> gateWords{
                    "buf", "not", "and", "nand", "or", "nor", "xor", "xnor"
                };
                for (auto idx = module + 2; idx + 4 < moduleEnd; ++idx) {
                    const auto& gw = tokens[idx].text;
                    if (!gateWords.contains(gw)) continue;
                    // Skip `or` inside sensitivity list `@(posedge a or negedge b)` by requiring `(` or `ident (`
                    auto cur = idx + 1;
                    if (cur < moduleEnd && tokens[cur].text == "#") {
                        ++cur;
                        if (cur < moduleEnd && tokens[cur].text == "(") cur = closeParen(tokens, cur) + 1;
                        else ++cur;
                    }
                    if (cur < moduleEnd && tokens[cur].kind == parser::HdlTokenKind::Identifier &&
                        cur + 1 < moduleEnd && tokens[cur + 1].text == "(") {
                        ++cur; // optional gate instance name
                    }
                    if (cur >= moduleEnd || tokens[cur].text != "(") continue;
                    const auto gClose = closeParen(tokens, cur);
                    if (gClose >= moduleEnd || gClose + 1 >= moduleEnd || tokens[gClose + 1].text != ";") continue;
                    std::vector<std::pair<std::size_t, std::size_t>> args;
                    int d = 0;
                    std::size_t aStart = cur + 1;
                    for (auto k = cur + 1; k < gClose; ++k) {
                        const auto& tk = tokens[k].text;
                        if (tk == "(" || tk == "[" || tk == "{") ++d;
                        else if (tk == ")" || tk == "]" || tk == "}") --d;
                        else if (d == 0 && tk == ",") { args.emplace_back(aStart, k); aStart = k + 1; }
                    }
                    args.emplace_back(aStart, gClose);
                    if (args.size() < 2) continue;
                    const auto outRef = parseAsyncSignalRef(tokens, args[0].first, args[0].second, constEval);
                    if (!outRef) continue;
                    if ((gw == "buf" || gw == "not") && args.size() == 2) {
                        std::optional<AsyncSignalRef> aliasSrc;
                        if (const auto inRef = parseAsyncSignalRef(tokens, args[1].first, args[1].second, constEval)) {
                            if (!mod.params.contains(inRef->baseName)) aliasSrc = *inRef;
                        }
                        if (aliasSrc) {
                            mod.drivers[outRef->key].push_back(
                                {outRef->identToken, outRef->key, outRef->baseName, aliasSrc,
                                 args[1].first, args[1].second, false, 0, 0, 0, true, std::string(gw), {args[1]}});
                            idx = gClose + 1;
                            continue;
                        }
                    }
                    std::vector<std::pair<std::size_t, std::size_t>> inArgs(args.begin() + 1, args.end());
                    mod.drivers[outRef->key].push_back(
                        {outRef->identToken, outRef->key, outRef->baseName, std::nullopt,
                         cur + 1, gClose, false, 0, 0, 0, true, std::string(gw), std::move(inArgs)});
                    idx = gClose + 1;
                }
            }

            // 1F. Collect combinational procedural drivers (`always @*`, `always_comb`, `always_latch`).
            for (auto index = module + 2; index < moduleEnd; ++index) {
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
                    int par = 0;
                    for (auto cursor = body; cursor < end; ++cursor) {
                        if (tokens[cursor].text == "(") { ++par; continue; }
                        if (tokens[cursor].text == ")") { if (par > 0) --par; continue; }
                        if (tokens[cursor].text == ";" || tokens[cursor].text == "begin" ||
                            tokens[cursor].text == "end" || tokens[cursor].text == "else") {
                            segment = cursor + 1;
                            continue;
                        }
                        if (par != 0 || (tokens[cursor].text != "=" && tokens[cursor].text != "<=")) continue;
                        if (const auto target = simpleAssignmentTarget(tokens, segment, cursor)) {
                            const auto lhsRef = parseAsyncSignalRef(tokens, *target, cursor, constEval)
                                .value_or(AsyncSignalRef{tokens[*target].text, tokens[*target].text, std::nullopt, *target});
                            auto rhsEnd = cursor + 1;
                            while (rhsEnd < end && tokens[rhsEnd].text != ";") ++rhsEnd;
                            mod.drivers[lhsRef.key].push_back(
                                {lhsRef.identToken, lhsRef.key, lhsRef.baseName, std::nullopt,
                                 cursor + 1, rhsEnd, true, index + 1, body, end, false, {}, {}});
                            cursor = rhsEnd;
                            segment = cursor + 1;
                        }
                    }
                }
                index = end == 0 ? index : end - 1;
            }

            // 1G. Parse module instantiations' port connections (named & positional) with exact actual token ranges.
            for (const auto& inst : unit.instances) {
                std::size_t instTok = moduleEnd;
                for (auto k = module + 2; k < moduleEnd; ++k) {
                    if (tokens[k].line == inst.location.line && tokens[k].text == inst.name) {
                        instTok = k;
                        break;
                    }
                }
                if (instTok >= moduleEnd) {
                    for (auto k = module + 2; k < moduleEnd; ++k) {
                        if (tokens[k].line == inst.location.line && tokens[k].text == inst.target) {
                            // Advance past optional #(...) and instance name
                            auto scan = k + 1;
                            if (scan < moduleEnd && tokens[scan].text == "#") {
                                ++scan;
                                if (scan < moduleEnd && tokens[scan].text == "(") scan = closeParen(tokens, scan) + 1;
                            }
                            if (scan < moduleEnd && tokens[scan].text == inst.name) instTok = scan;
                            break;
                        }
                    }
                }
                if (instTok >= moduleEnd) continue;
                auto pOpen = instTok + 1;
                if (pOpen < moduleEnd && tokens[pOpen].text == "[") {
                    int bd = 0;
                    for (; pOpen < moduleEnd; ++pOpen) {
                        if (tokens[pOpen].text == "[") ++bd;
                        else if (tokens[pOpen].text == "]" && --bd == 0) { ++pOpen; break; }
                    }
                }
                if (pOpen >= moduleEnd || tokens[pOpen].text != "(") continue;
                const auto pClose = closeParen(tokens, pOpen);
                if (pClose >= moduleEnd) continue;

                InstConnInfo ic;
                ic.targetModule = inst.target;
                ic.instIndex = mod.instances.size();

                int d = 0;
                std::size_t itemStart = pOpen + 1;
                std::size_t posIdx = 0;
                for (auto k = pOpen + 1; k <= pClose; ++k) {
                    const bool atEnd = (k == pClose);
                    if (!atEnd) {
                        const auto& tk = tokens[k].text;
                        if (tk == "(" || tk == "[" || tk == "{") { ++d; continue; }
                        if (tk == ")" || tk == "]" || tk == "}") { --d; continue; }
                        if (d != 0 || tk != ",") continue;
                    }
                    if (itemStart < k) {
                        if (tokens[itemStart].text == "." && itemStart + 1 < k &&
                            tokens[itemStart + 1].kind == parser::HdlTokenKind::Identifier) {
                            const std::string formal = tokens[itemStart + 1].text;
                            if (itemStart + 2 < k && tokens[itemStart + 2].text == "(") {
                                const auto aClose = closeParen(tokens, itemStart + 2);
                                if (aClose < k && itemStart + 3 < aClose) {
                                    ic.conns.push_back({formal, itemStart + 3, aClose, itemStart + 3});
                                }
                            } else if (itemStart + 2 == k) {
                                // SystemVerilog implicit named port `.formal`
                                ic.conns.push_back({formal, itemStart + 1, itemStart + 2, itemStart + 1});
                            }
                        } else {
                            // Positional connection: encode position as "#N", resolved after Pass 1
                            ic.conns.push_back({"#" + std::to_string(posIdx), itemStart, k, itemStart});
                        }
                        ++posIdx;
                    }
                    itemStart = k + 1;
                }
                mod.instances.push_back(std::move(ic));
            }

            const std::size_t mIdx = modules.size();
            modulesByName[mod.name].push_back(mIdx);
            modules.push_back(std::move(mod));
        }
    }

    if (modules.empty()) return;

    // Pass 2: Resolve positional connection formal names & build parent->child lookup indices.
    struct InstRef {
        std::size_t parentMod{0};
        std::size_t instIdx{0};
        std::size_t connIdx{0};
    };
    // childMod -> formalPortName -> list of parent instance connections
    std::map<std::pair<std::size_t, std::string>, std::vector<InstRef>> childInputCallers;
    // (parentMod, parentSignalKeyOrBase) -> list of {childMod, formalPortName, parentInstIdx}
    struct ChildOutputSource {
        std::size_t childMod{0};
        std::string formalPort;
        std::size_t parentInstIdx{0};
    };
    std::map<std::pair<std::size_t, std::string>, std::vector<ChildOutputSource>> parentNetFromChildOut;

    for (std::size_t pm = 0; pm < modules.size(); ++pm) {
        auto& pMod = modules[pm];
        const auto& pTokens = *files[pMod.fileIdx].tokens;
        AsyncResetConstEval pConstEval(pTokens, pMod.params);
        for (std::size_t ii = 0; ii < pMod.instances.size(); ++ii) {
            auto& ic = pMod.instances[ii];
            const auto cit = modulesByName.find(ic.targetModule);
            if (cit == modulesByName.end() || cit->second.size() != 1) continue;
            const std::size_t cm = cit->second.front();
            const auto& cMod = modules[cm];
            for (std::size_t ci = 0; ci < ic.conns.size(); ++ci) {
                auto& conn = ic.conns[ci];
                if (!conn.formal.empty() && conn.formal[0] == '#') {
                    const std::size_t posNum = std::stoull(conn.formal.substr(1));
                    if (posNum < cMod.ports.size()) conn.formal = cMod.ports[posNum].name;
                    else continue;
                }
                const auto dirIt = cMod.portDirs.find(conn.formal);
                if (dirIt == cMod.portDirs.end()) continue;
                if (dirIt->second == parser::PortDirection::Input ||
                    dirIt->second == parser::PortDirection::Inout) {
                    childInputCallers[{cm, conn.formal}].push_back({pm, ii, ci});
                }
                if (dirIt->second == parser::PortDirection::Output ||
                    dirIt->second == parser::PortDirection::Inout) {
                    if (const auto actRef = parseAsyncSignalRef(pTokens, conn.actualBegin, conn.actualEnd, pConstEval)) {
                        parentNetFromChildOut[{pm, actRef->key}].push_back({cm, conn.formal, ii});
                        if (actRef->key != actRef->baseName) {
                            parentNetFromChildOut[{pm, actRef->baseName}].push_back({cm, conn.formal, ii});
                        }
                    }
                }
            }
        }
    }

    // Helper: extract single-bit concatenation slice for `assign bus = {e_n, ..., e_0};` when querying `bus[k]`.
    auto tryExtractConcatBit = [&](const ModuleModel& mod, const ResetDriver& drv,
                                   std::int64_t logicalBit) -> std::optional<std::pair<std::size_t, std::size_t>> {
        const auto& tokens = *files[mod.fileIdx].tokens;
        auto a = drv.rhsBegin, b = drv.rhsEnd;
        while (a < b && tokens[a].text == "(" && closeParen(tokens, a) + 1 == b) { ++a; --b; }
        if (a >= b || tokens[a].text != "{" || tokens[b - 1].text != "}") return std::nullopt;
        // Split top-level comma items (skip replication `{N{...}}`)
        std::vector<std::pair<std::size_t, std::size_t>> items;
        int d = 0;
        std::size_t start = a + 1;
        for (auto k = a + 1; k + 1 < b; ++k) {
            const auto& tk = tokens[k].text;
            if (d == 0 && tk == "{") return std::nullopt; // replication or nested concat
            if (tk == "(" || tk == "[" || tk == "{") ++d;
            else if (tk == ")" || tk == "]" || tk == "}") --d;
            else if (d == 0 && tk == ",") { items.emplace_back(start, k); start = k + 1; }
        }
        items.emplace_back(start, b - 1);
        AsyncResetRange rng{static_cast<int>(items.size()) - 1, 0, true};
        if (const auto rit = mod.signalRanges.find(drv.targetBase); rit != mod.signalRanges.end()) {
            rng = rit->second;
        }
        const int phys = rng.toPhysical(static_cast<int>(logicalBit));
        // Only slice when every element is 1-bit (count matches declared width)
        if (static_cast<int>(items.size()) != rng.width() || phys < 0 || phys >= static_cast<int>(items.size())) {
            return std::nullopt;
        }
        const std::size_t itemIdx = items.size() - 1 - static_cast<std::size_t>(phys);
        return items[itemIdx];
    };

    // Combinational cone reconvergence analyzer (R-5-3 / 6.2.3).
    // Preserves P03a disputed default on single `^`, `^~`, `~^`, `==`, `!=` untouched!
    struct LeafPolarityStats {
        int posCount{0};
        int negCount{0};
    };
    struct ParentBindingCtx {
        std::size_t parentMod{0};
        std::size_t parentInstIdx{0};
    };

    auto analyzeExprCone = [&](std::size_t startModIdx,
                               std::size_t exprBegin,
                               std::size_t exprEnd,
                               const std::string& startSigKey,
                               std::optional<ParentBindingCtx> initParentCtx,
                               const ResetDriver* startDriver = nullptr) -> bool {
        std::map<std::string, LeafPolarityStats> leaves;
        bool hasMultiDriver = false;
        bool hasHazardOp = false;

        std::function<void(std::size_t, std::size_t, std::size_t, bool,
                           std::set<std::string>&, std::optional<ParentBindingCtx>, int)> walkExpr;

        auto walkDriverInMod = [&](std::size_t mIdx, const ResetDriver& drv, bool inverted,
                                   std::set<std::string>& activeStack,
                                   std::optional<ParentBindingCtx> pCtx, int depth) {
            const auto& mod = modules[mIdx];
            const auto& tokens = *files[mod.fileIdx].tokens;
            AsyncResetConstEval cEval(tokens, mod.params);

            if (drv.gatePrimitive) {
                if (drv.gateOp == "buf") {
                    for (const auto& [ia, ib] : drv.gateInputs) walkExpr(mIdx, ia, ib, inverted, activeStack, pCtx, depth + 1);
                    return;
                }
                if (drv.gateOp == "not") {
                    for (const auto& [ia, ib] : drv.gateInputs) walkExpr(mIdx, ia, ib, !inverted, activeStack, pCtx, depth + 1);
                    return;
                }
                if (drv.gateOp == "and" || drv.gateOp == "or") {
                    for (const auto& [ia, ib] : drv.gateInputs) walkExpr(mIdx, ia, ib, inverted, activeStack, pCtx, depth + 1);
                    return;
                }
                if (drv.gateOp == "nand" || drv.gateOp == "nor") {
                    for (const auto& [ia, ib] : drv.gateInputs) walkExpr(mIdx, ia, ib, !inverted, activeStack, pCtx, depth + 1);
                    return;
                }
                if (drv.gateOp == "xor" || drv.gateOp == "xnor") {
                    hasHazardOp = true;
                    for (const auto& [ia, ib] : drv.gateInputs) {
                        walkExpr(mIdx, ia, ib, inverted, activeStack, pCtx, depth + 1);
                        walkExpr(mIdx, ia, ib, !inverted, activeStack, pCtx, depth + 1);
                    }
                    return;
                }
            }

            if (drv.proceduralComb && drv.procBodyBegin < drv.procBodyEnd) {
                // Analyze combinational procedural `always @*` / `always_comb` control flow for `drv.targetKey`.
                // Detect `if (c) target = e1; else target = e2;`, default + conditional override, or `case`.
                struct ProcAssign {
                    std::size_t rhsA{0};
                    std::size_t rhsB{0};
                    bool isConst{false};
                    std::optional<bool> constBit;
                };
                std::vector<ProcAssign> assigns;
                std::vector<std::pair<std::size_t, std::size_t>> branchConds;
                bool hasCaseControl = false;
                auto seg = drv.procBodyBegin;
                int par = 0;
                for (auto k = drv.procBodyBegin; k < drv.procBodyEnd; ++k) {
                    const auto& tk = tokens[k].text;
                    if (tk == "if" && k + 1 < drv.procBodyEnd && tokens[k + 1].text == "(") {
                        const auto cl = closeParen(tokens, k + 1);
                        if (cl < drv.procBodyEnd) {
                            branchConds.emplace_back(k + 2, cl);
                            k = cl;
                            seg = cl + 1;
                            continue;
                        }
                    }
                    if (tk == "case" || tk == "casex" || tk == "casez") {
                        hasCaseControl = true;
                    }
                    if (tk == "(") { ++par; continue; }
                    if (tk == ")") { if (par > 0) --par; continue; }
                    if (tk == ";" || tk == "begin" || tk == "end" || tk == "else") { seg = k + 1; continue; }
                    if (par == 0 && (tk == "=" || tk == "<=")) {
                        if (const auto tgt = simpleAssignmentTarget(tokens, seg, k)) {
                            const auto ref = parseAsyncSignalRef(tokens, *tgt, k, cEval)
                                .value_or(AsyncSignalRef{tokens[*tgt].text, tokens[*tgt].text, std::nullopt, *tgt});
                            if (ref.key == drv.targetKey || ref.baseName == drv.targetBase) {
                                auto rEnd = k + 1;
                                while (rEnd < drv.procBodyEnd && tokens[rEnd].text != ";") ++rEnd;
                                const auto cv = cEval.eval(k + 1, rEnd);
                                std::optional<bool> cbit;
                                if (cv && !cv->hasXZ) {
                                    if (cv->isFillAllOnes || cv->val == 1) cbit = true;
                                    else if (cv->val == 0) cbit = false;
                                }
                                assigns.push_back({k + 1, rEnd, cv.has_value(), cbit});
                                k = rEnd;
                                seg = k + 1;
                            }
                        }
                    }
                }
                if (assigns.size() <= 1 && branchConds.empty() && !hasCaseControl) {
                    walkExpr(mIdx, drv.rhsBegin, drv.rhsEnd, inverted, activeStack, pCtx, depth + 1);
                    return;
                }
                int nonConstAssigns = 0;
                for (const auto& a : assigns) {
                    if (!a.isConst) ++nonConstAssigns;
                    walkExpr(mIdx, a.rhsA, a.rhsB, inverted, activeStack, pCtx, depth + 1);
                }
                if (hasCaseControl && nonConstAssigns >= 2) {
                    hasHazardOp = true;
                    return;
                }
                for (const auto& [ca, cb] : branchConds) {
                    if (nonConstAssigns >= 2) {
                        // `if (c) target = nonConst1; else target = nonConst2;` -> complementary mux on `c`!
                        walkExpr(mIdx, ca, cb, inverted, activeStack, pCtx, depth + 1);
                        walkExpr(mIdx, ca, cb, !inverted, activeStack, pCtx, depth + 1);
                    } else if (assigns.size() == 2) {
                        // One arm is constant 0/1, other arm is non-constant -> exact Shannon polarity!
                        bool constArmIsOne = false;
                        bool constArmIsSecond = assigns[1].isConst;
                        if (constArmIsSecond && assigns[1].constBit) constArmIsOne = *assigns[1].constBit;
                        else if (!constArmIsSecond && assigns[0].constBit) constArmIsOne = *assigns[0].constBit;
                        // c ? t : 0 => c & t (inv); c ? t : 1 => ~c | t (!inv);
                        // c ? 1 : f => c | f (inv); c ? 0 : f => ~c & f (!inv)
                        const bool flipCond = constArmIsSecond ? constArmIsOne : !constArmIsOne;
                        walkExpr(mIdx, ca, cb, flipCond ? !inverted : inverted, activeStack, pCtx, depth + 1);
                    } else {
                        walkExpr(mIdx, ca, cb, inverted, activeStack, pCtx, depth + 1);
                    }
                }
                return;
            }

            walkExpr(mIdx, drv.rhsBegin, drv.rhsEnd, inverted, activeStack, pCtx, depth + 1);
        };

        walkExpr = [&](std::size_t mIdx, std::size_t a, std::size_t b, bool inverted,
                       std::set<std::string>& activeStack,
                       std::optional<ParentBindingCtx> pCtx, int depth) {
            if (a >= b || depth > 24) return;
            const auto& mod = modules[mIdx];
            const auto& tokens = *files[mod.fileIdx].tokens;
            AsyncResetConstEval cEval(tokens, mod.params);

            while (a < b && tokens[a].text == "(" && closeParen(tokens, a) + 1 == b) { ++a; --b; }
            if (a >= b) return;
            // Pure constant subexpression (numeric literal or parameter expression) -> no runtime leaf!
            if (cEval.eval(a, b).has_value()) return;

            // Unary operators (including reductions)
            if (tokens[a].text == "!" || tokens[a].text == "~" ||
                tokens[a].text == "~&" || tokens[a].text == "~|") {
                walkExpr(mIdx, a + 1, b, !inverted, activeStack, pCtx, depth + 1);
                return;
            }
            if (tokens[a].text == "+" || tokens[a].text == "&" || tokens[a].text == "|") {
                walkExpr(mIdx, a + 1, b, inverted, activeStack, pCtx, depth + 1);
                return;
            }
            if (tokens[a].text == "^" || tokens[a].text == "~^" || tokens[a].text == "^~") {
                hasHazardOp = true;
                walkExpr(mIdx, a + 1, b, inverted, activeStack, pCtx, depth + 1);
                walkExpr(mIdx, a + 1, b, !inverted, activeStack, pCtx, depth + 1);
                return;
            }

            // Ternary `c ? t : f` with exact Shannon simplification when one arm is constant 0/1!
            {
                int d = 0, qNest = 0;
                std::size_t qPos = b, cPos = b;
                for (auto k = a; k < b; ++k) {
                    const auto& t = tokens[k].text;
                    if (t == "(" || t == "[" || t == "{") { ++d; continue; }
                    if (t == ")" || t == "]" || t == "}") { --d; continue; }
                    if (d != 0) continue;
                    if (t == "?") { if (qPos == b) qPos = k; else ++qNest; }
                    else if (t == ":" && qPos < b) { if (qNest == 0) { cPos = k; break; } --qNest; }
                }
                if (qPos < cPos && cPos < b) {
                    const auto tv = cEval.eval(qPos + 1, cPos);
                    const auto fv = cEval.eval(cPos + 1, b);
                    auto constBitOf = [](const std::optional<AsyncResetConstVal>& v) -> std::optional<bool> {
                        if (!v || v->hasXZ) return std::nullopt;
                        if (v->isFillAllOnes || v->val == 1) return true;
                        if (v->val == 0) return false;
                        return std::nullopt;
                    };
                    const auto tb = constBitOf(tv);
                    const auto fb = constBitOf(fv);
                    if (tb && fb) return; // constant
                    if (fb) {
                        // c ? t : 0 => c & t ; c ? t : 1 => ~c | t
                        walkExpr(mIdx, a, qPos, *fb ? !inverted : inverted, activeStack, pCtx, depth + 1);
                        walkExpr(mIdx, qPos + 1, cPos, inverted, activeStack, pCtx, depth + 1);
                    } else if (tb) {
                        // c ? 1 : f => c | f ; c ? 0 : f => ~c & f
                        walkExpr(mIdx, a, qPos, *tb ? inverted : !inverted, activeStack, pCtx, depth + 1);
                        walkExpr(mIdx, cPos + 1, b, inverted, activeStack, pCtx, depth + 1);
                    } else {
                        // Full 2:1 mux: selector `c` reconverges with complementary polarities!
                        walkExpr(mIdx, a, qPos, inverted, activeStack, pCtx, depth + 1);
                        walkExpr(mIdx, a, qPos, !inverted, activeStack, pCtx, depth + 1);
                        walkExpr(mIdx, qPos + 1, cPos, inverted, activeStack, pCtx, depth + 1);
                        walkExpr(mIdx, cPos + 1, b, inverted, activeStack, pCtx, depth + 1);
                    }
                    return;
                }
            }

            auto findBinOp = [&](auto pred) -> std::optional<std::size_t> {
                int nd = 0;
                for (auto k = a; k < b; ++k) {
                    const auto& t = tokens[k].text;
                    if (t == "(" || t == "[" || t == "{") { ++nd; continue; }
                    if (t == ")" || t == "]" || t == "}") { --nd; continue; }
                    if (nd == 0 && k > a && pred(t)) return k;
                }
                return std::nullopt;
            };
            if (auto op = findBinOp([](const std::string& t) { return t == "||" || t == "|"; })) {
                walkExpr(mIdx, a, *op, inverted, activeStack, pCtx, depth + 1);
                walkExpr(mIdx, *op + 1, b, inverted, activeStack, pCtx, depth + 1);
                return;
            }
            // P03a disputed default preserved untouched (`^`, `^~`, `~^`, `==`, `!=`)!
            if (auto op = findBinOp([](const std::string& t) {
                    return t == "^" || t == "^~" || t == "~^" || t == "==" || t == "!=";
                })) {
                hasHazardOp = true;
                walkExpr(mIdx, a, *op, inverted, activeStack, pCtx, depth + 1);
                walkExpr(mIdx, a, *op, !inverted, activeStack, pCtx, depth + 1);
                walkExpr(mIdx, *op + 1, b, inverted, activeStack, pCtx, depth + 1);
                walkExpr(mIdx, *op + 1, b, !inverted, activeStack, pCtx, depth + 1);
                return;
            }
            if (auto op = findBinOp([](const std::string& t) { return t == "&&" || t == "&"; })) {
                walkExpr(mIdx, a, *op, inverted, activeStack, pCtx, depth + 1);
                walkExpr(mIdx, *op + 1, b, inverted, activeStack, pCtx, depth + 1);
                return;
            }

            // Leaf signal reference (with constant bit-select preserved so a[0] != a[1]!)
            const auto sigRef = parseAsyncSignalRef(tokens, a, b, cEval);
            if (!sigRef) return;
            if (mod.params.contains(sigRef->baseName)) return;

            const std::string stackKey = std::to_string(mIdx) + ":" + sigRef->key;
            if (activeStack.contains(stackKey)) return;

            // 1. Expand local combinational driver (if not sequential register)
            if (!mod.sequentialTargets.contains(sigRef->key) &&
                !mod.sequentialTargets.contains(sigRef->baseName)) {
                auto expandDriverList = [&](const std::vector<ResetDriver>& dlist,
                                            std::optional<std::int64_t> bitSlice) -> bool {
                    if (dlist.empty()) return false;
                    // Count distinct continuous drivers (same procedural block is 1 driver, not multi-driver)
                    std::size_t distinctCont = 0;
                    for (const auto& up : dlist) if (!up.proceduralComb) ++distinctCont;
                    if (distinctCont > 1) hasMultiDriver = true;
                    activeStack.insert(stackKey);
                    for (const auto& up : dlist) {
                        if (bitSlice && up.targetKey == up.targetBase) {
                            if (const auto elem = tryExtractConcatBit(mod, up, *bitSlice)) {
                                walkExpr(mIdx, elem->first, elem->second, inverted, activeStack, pCtx, depth + 1);
                                continue;
                            }
                        }
                        walkDriverInMod(mIdx, up, inverted, activeStack, pCtx, depth + 1);
                    }
                    activeStack.erase(stackKey);
                    return true;
                };
                if (const auto dit = mod.drivers.find(sigRef->key); dit != mod.drivers.end()) {
                    if (expandDriverList(dit->second, std::nullopt)) return;
                }
                if (sigRef->key != sigRef->baseName) {
                    if (const auto dit = mod.drivers.find(sigRef->baseName); dit != mod.drivers.end()) {
                        if (expandDriverList(dit->second, sigRef->bitIndex)) return;
                    }
                }
            }

            // 2. Expand child instance output port driving this signal in `mIdx`
            if (const auto oit = parentNetFromChildOut.find({mIdx, sigRef->key});
                oit != parentNetFromChildOut.end() && !oit->second.empty()) {
                activeStack.insert(stackKey);
                for (const auto& src : oit->second) {
                    const auto& cMod = modules[src.childMod];
                    if (cMod.sequentialTargets.contains(src.formalPort)) continue;
                    const auto cdit = cMod.drivers.find(src.formalPort);
                    if (cdit == cMod.drivers.end() || cdit->second.empty()) continue;
                    ParentBindingCtx childParentCtx{mIdx, src.parentInstIdx};
                    for (const auto& up : cdit->second) {
                        walkDriverInMod(src.childMod, up, inverted, activeStack, childParentCtx, depth + 1);
                    }
                }
                activeStack.erase(stackKey);
                return;
            }

            // 3. If expanding inside a child module and `sigRef` is an input port bound in `pCtx`, substitute!
            if (pCtx) {
                const auto pdir = mod.portDirs.find(sigRef->baseName);
                if (pdir != mod.portDirs.end() &&
                    (pdir->second == parser::PortDirection::Input || pdir->second == parser::PortDirection::Inout)) {
                    const auto& pInst = modules[pCtx->parentMod].instances[pCtx->parentInstIdx];
                    for (const auto& conn : pInst.conns) {
                        if (conn.formal == sigRef->baseName) {
                            activeStack.insert(stackKey);
                            walkExpr(pCtx->parentMod, conn.actualBegin, conn.actualEnd, inverted, activeStack, std::nullopt, depth + 1);
                            activeStack.erase(stackKey);
                            return;
                        }
                    }
                }
            }

            const std::string leafKey = std::to_string(mIdx) + ":" + sigRef->key;
            auto& st = leaves[leafKey];
            if (inverted) ++st.negCount;
            else ++st.posCount;
        };

        std::set<std::string> stack{std::to_string(startModIdx) + ":" + startSigKey};
        if (startDriver) {
            walkDriverInMod(startModIdx, *startDriver, false, stack, initParentCtx, 0);
        } else {
            walkExpr(startModIdx, exprBegin, exprEnd, false, stack, initParentCtx, 0);
        }
        if (hasMultiDriver || hasHazardOp) return true;
        for (const auto& [sig, st] : leaves) {
            if (st.posCount > 0 && st.negCount > 0) return true;
        }
        return false;
    };

    // Pass 3: Context-sensitive hierarchical fixed-point traversal & independent A-5-2 / R-5-3 emission!
    struct WorkItem {
        std::size_t modIdx{0};
        std::string sigKey;
        std::optional<ParentBindingCtx> caller; // set when descending into a specific instance output
    };

    std::vector<WorkItem> worklist;
    for (std::size_t mi = 0; mi < modules.size(); ++mi) {
        for (const auto& sig : modules[mi].asynchronousResets) {
            worklist.push_back({mi, sig, std::nullopt});
        }
    }

    std::set<std::tuple<std::size_t, std::string, int, int>> visited;
    std::set<std::pair<std::size_t, std::size_t>> reportedA52;
    std::set<std::pair<std::size_t, std::size_t>> reportedR53;
    std::set<std::tuple<std::size_t, std::size_t, std::string>> reportedA52Proc;
    std::set<std::tuple<std::size_t, std::size_t, std::string>> reportedR53Proc;

    auto emitMapped = [&](std::size_t fileIdx, std::string_view clauseId,
                          std::size_t line, std::size_t column, std::string message) {
        const auto& f = files[fileIdx];
        const auto before = result.violations.size();
        emit(result, clauseId, *f.source, line, column, std::move(message));
        if (f.view && result.violations.size() > before) {
            auto& v = result.violations.back();
            const auto mapped = f.view->reportLocation(v.line, v.column);
            v.identity = DiagnosticIdentity{
                f.inputOrdinal, "expanded:" + v.ruleId, before,
                {f.view->input().path(), v.line, v.column, 0}, !mapped.exactToken};
            v.file = mapped.location.file;
            v.line = mapped.location.line;
            v.column = mapped.location.column;
        }
    };

    while (!worklist.empty()) {
        auto item = std::move(worklist.back());
        worklist.pop_back();
        const int cModKey = item.caller ? static_cast<int>(item.caller->parentMod) : -1;
        const int cInstKey = item.caller ? static_cast<int>(item.caller->parentInstIdx) : -1;
        if (!visited.emplace(item.modIdx, item.sigKey, cModKey, cInstKey).second) continue;

        const auto& mod = modules[item.modIdx];
        const auto& tokens = *files[mod.fileIdx].tokens;
        AsyncResetConstEval constEval(tokens, mod.params);

        // Extract base name and optional bit index from `item.sigKey`
        std::string baseName = item.sigKey;
        std::optional<std::int64_t> bitIdx;
        if (const auto lb = item.sigKey.find('['); lb != std::string::npos && item.sigKey.back() == ']') {
            baseName = item.sigKey.substr(0, lb);
            const auto inner = item.sigKey.substr(lb + 1, item.sigKey.size() - lb - 2);
            if (inner.find(':') == std::string::npos) {
                try { bitIdx = std::stoll(inner); } catch (...) {}
            }
        }

        // Sequential reset generator stops combinational/reconvergent reporting cleanly!
        if (mod.sequentialTargets.contains(item.sigKey) || mod.sequentialTargets.contains(baseName)) {
            continue;
        }

        bool foundLocalDriver = false;
        auto processDrivers = [&](const std::vector<ResetDriver>& dlist,
                                  std::optional<std::int64_t> sliceBit) {
            foundLocalDriver = true;
            std::size_t distinctContDrivers = 0;
            for (const auto& d : dlist) if (!d.proceduralComb) ++distinctContDrivers;
            const bool multiDriversOnSameNet = distinctContDrivers > 1;

            for (const auto& driver : dlist) {
                // If querying a single bit `bus[k]` of a whole-bus concatenation driver, resolve that exact bit!
                if (sliceBit && driver.targetKey == driver.targetBase) {
                    if (const auto elem = tryExtractConcatBit(mod, driver, *sliceBit)) {
                        if (const auto al = parseAsyncAliasExpr(tokens, elem->first, elem->second, constEval)) {
                            if (!mod.params.contains(al->first.baseName)) {
                                worklist.push_back({item.modIdx, al->first.key, item.caller});
                                continue;
                            }
                        }
                        const auto& token = tokens[driver.targetToken];
                        const auto message = "异步复位" + item.sigKey + "用组合逻辑驱动";
                        if (reportedA52.emplace(mod.fileIdx, elem->first).second) {
                            emitMapped(mod.fileIdx, "GJB10157.6.2.7", token.line, 1, message);
                        }
                        if ((multiDriversOnSameNet ||
                             analyzeExprCone(item.modIdx, elem->first, elem->second, item.sigKey, item.caller)) &&
                            reportedR53.emplace(mod.fileIdx, elem->first).second) {
                            emitMapped(mod.fileIdx, "GJB10157.6.2.3", token.line, 1,
                                       message + "（存在互补/多路径重汇聚毛刺风险）");
                        }
                        continue;
                    }
                }

                if (driver.aliasSource) {
                    worklist.push_back({item.modIdx, driver.aliasSource->key, item.caller});
                } else {
                    const auto& token = tokens[driver.targetToken];
                    const auto message = "异步复位" + token.text + "用组合逻辑驱动";
                    const bool procDedupA52 = driver.proceduralComb
                        ? reportedA52Proc.emplace(mod.fileIdx, driver.procId, token.text).second
                        : true;
                    if (procDedupA52 && reportedA52.emplace(mod.fileIdx, driver.targetToken).second) {
                        emitMapped(mod.fileIdx, "GJB10157.6.2.7", token.line, 1, message);
                    }
                    const bool procDedupR53 = driver.proceduralComb
                        ? reportedR53Proc.emplace(mod.fileIdx, driver.procId, token.text).second
                        : true;
                    if ((multiDriversOnSameNet ||
                         analyzeExprCone(item.modIdx, driver.rhsBegin, driver.rhsEnd,
                                         driver.targetKey, item.caller, &driver)) &&
                        procDedupR53 && reportedR53.emplace(mod.fileIdx, driver.targetToken).second) {
                        emitMapped(mod.fileIdx, "GJB10157.6.2.3", token.line, 1,
                                   message + "（存在互补/多路径重汇聚毛刺风险）");
                    }
                }
            }
        };

        if (const auto dit = mod.drivers.find(item.sigKey); dit != mod.drivers.end() && !dit->second.empty()) {
            processDrivers(dit->second, std::nullopt);
        } else if (item.sigKey != baseName) {
            if (const auto dit2 = mod.drivers.find(baseName); dit2 != mod.drivers.end() && !dit2->second.empty()) {
                processDrivers(dit2->second, bitIdx);
            }
        }

        // Downward propagation: if `item.sigKey` is driven by a child instance's output port, descend with caller context!
        if (!foundLocalDriver) {
            auto tryDescend = [&](const std::string& lookupKey) {
                const auto oit = parentNetFromChildOut.find({item.modIdx, lookupKey});
                if (oit == parentNetFromChildOut.end()) return;
                for (const auto& src : oit->second) {
                    worklist.push_back({src.childMod, src.formalPort, ParentBindingCtx{item.modIdx, src.parentInstIdx}});
                }
            };
            tryDescend(item.sigKey);
            if (item.sigKey != baseName) tryDescend(baseName);
        }

        // Upward propagation: if `item.sigKey` reaches an input/inout port of `mod`, propagate to parent instance(s)!
        const auto pdir = mod.portDirs.find(baseName);
        if (pdir != mod.portDirs.end() &&
            (pdir->second == parser::PortDirection::Input || pdir->second == parser::PortDirection::Inout)) {
            auto propagateToConn = [&](std::size_t pm, std::size_t instIdx, std::size_t connIdx) {
                const auto& pMod = modules[pm];
                const auto& pTokens = *files[pMod.fileIdx].tokens;
                const auto& conn = pMod.instances[instIdx].conns[connIdx];
                AsyncResetConstEval pConstEval(pTokens, pMod.params);
                if (pConstEval.eval(conn.actualBegin, conn.actualEnd).has_value()) return; // constant tied port
                if (const auto al = parseAsyncAliasExpr(pTokens, conn.actualBegin, conn.actualEnd, pConstEval)) {
                    if (!pMod.params.contains(al->first.baseName)) {
                        std::string nextKey = al->first.key;
                        if (bitIdx && !al->first.bitIndex) {
                            nextKey = al->first.baseName + "[" + std::to_string(*bitIdx) + "]";
                        }
                        worklist.push_back({pm, nextKey, std::nullopt});
                        return;
                    }
                }
                // Inline combinational expression in port map (e.g. `.arst_n((a & gate) | (~a & b))` or `.arst_n(a & gate)`)!
                const auto& tok = pTokens[conn.reportToken];
                const auto message = "异步复位" + conn.formal + "用组合逻辑驱动";
                if (reportedA52.emplace(pMod.fileIdx, conn.reportToken).second) {
                    emitMapped(pMod.fileIdx, "GJB10157.6.2.7", tok.line, 1, message);
                }
                if (analyzeExprCone(pm, conn.actualBegin, conn.actualEnd, conn.formal, std::nullopt) &&
                    reportedR53.emplace(pMod.fileIdx, conn.reportToken).second) {
                    emitMapped(pMod.fileIdx, "GJB10157.6.2.3", tok.line, 1,
                               message + "（存在互补/多路径重汇聚毛刺风险）");
                }
            };

            if (item.caller) {
                // Context-sensitive: ONLY return to the exact caller instance we descended from!
                const auto& pInst = modules[item.caller->parentMod].instances[item.caller->parentInstIdx];
                for (std::size_t ci = 0; ci < pInst.conns.size(); ++ci) {
                    if (pInst.conns[ci].formal == baseName) {
                        propagateToConn(item.caller->parentMod, item.caller->parentInstIdx, ci);
                    }
                }
            } else {
                // Intrinsic async reset of `mod` -> propagate upward to all instantiations of `mod`!
                const auto cit = childInputCallers.find({item.modIdx, baseName});
                if (cit != childInputCallers.end()) {
                    for (const auto& iref : cit->second) {
                        propagateToConn(iref.parentMod, iref.instIdx, iref.connIdx);
                    }
                }
            }
        }
    }
}

void checkCombinationalOutputUsedAsAsyncReset(
    AnalysisResult& result, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens) {
    auto tokPtr = std::make_shared<std::vector<parser::HdlToken>>(tokens);
    std::vector<ExpandedAsyncResetFile> single;
    single.push_back({&source, nullptr, 0, tokPtr, result.structure});
    checkCombinationalOutputUsedAsAsyncResetProject(result, single);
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
        if (begin < end && (tokens[begin].text == "!" || tokens[begin].text == "~")) ++begin;
        if (begin + 1 == end && tokens[begin].kind == parser::HdlTokenKind::Identifier) {
            return begin;
        }
        if (begin + 3 == end && (tokens[begin + 1].text == "==" || tokens[begin + 1].text == "!=")) {
            if (tokens[begin].kind == parser::HdlTokenKind::Identifier &&
                tokens[begin + 2].kind == parser::HdlTokenKind::Number) return begin;
            if (tokens[begin + 2].kind == parser::HdlTokenKind::Identifier &&
                tokens[begin].kind == parser::HdlTokenKind::Number) return begin + 2;
        }
        return std::nullopt;
    };

    // Known reset signals collected from design timing analysis
    std::set<std::string> knownResets;
    for (const auto& unit : result.structure) {
        if (unit.kind != parser::DesignUnitKind::VerilogModule ||
            unit.location.file.lexically_normal() != source.path().lexically_normal()) continue;
        for (const auto& rst : unit.resets) knownResets.insert(rst.signal);
    }

    const auto isResetBranchStructure = [&](std::size_t ifToken, std::size_t limit,
                                            const std::string& condName,
                                            const std::set<std::string>& moduleParams) -> bool {
        (void)condName;
        const auto close = closeParen(tokens, ifToken + 1);
        if (close >= limit || close + 1 >= limit) return false;
        const auto thenBegin = close + 1;
        const auto thenEnd = statementEnd(tokens, thenBegin);
        if (thenEnd >= limit || tokens[thenEnd].text != "else" || thenEnd + 1 >= limit) return false;
        const auto elseBegin = thenEnd + 1;
        const auto elseEnd = statementEnd(tokens, elseBegin);
        if (elseEnd <= elseBegin || elseEnd > limit) return false;

        // Purely structural synchronous-reset identification (ZERO name-substring heuristics):
        // The `if` condition is already proven by `directConditionIdentifier` to be a
        // loop-invariant scalar control signal (not per-bit indexed like `en[i]` / `mask[i]`).
        // Verify that one branch assigns ONLY constant values (literals or parameters) to
        // register target(s) while the opposite branch assigns non-constant runtime data
        // to the same target(s) (supporting both normal and reversed if/else polarities).
        bool thenHasAssign = false, thenAllConst = true, thenHasRuntime = false;
        bool elseHasAssign = false, elseAllConst = true, elseHasRuntime = false;
        std::set<std::string> thenTargets, elseTargets;
        auto scanBranch = [&](std::size_t bBegin, std::size_t bEnd,
                              bool& hasAssign, bool& allConst, bool& hasRuntime,
                              std::set<std::string>& tgts) {
            auto seg = bBegin;
            int rDepth = 0;
            for (auto k = bBegin; k < bEnd; ++k) {
                const auto& tx = tokens[k].text;
                if (tx == "(") { ++rDepth; continue; }
                if (tx == ")") { --rDepth; continue; }
                if (rDepth == 0 && tx == ";") { seg = k + 1; continue; }
                if (rDepth != 0 || (tx != "=" && tx != "<=")) continue;
                const auto tgt = simpleAssignmentTarget(tokens, seg, k);
                if (!tgt) continue;
                hasAssign = true;
                tgts.insert(tokens[*tgt].text);
                auto rhsEnd = k + 1;
                while (rhsEnd < bEnd && tokens[rhsEnd].text != ";") ++rhsEnd;
                bool rhsRuntime = false;
                for (auto r = k + 1; r < rhsEnd; ++r) {
                    if (tokens[r].kind == parser::HdlTokenKind::Identifier &&
                        !moduleParams.contains(tokens[r].text)) {
                        rhsRuntime = true;
                        break;
                    }
                }
                if (rhsRuntime) {
                    allConst = false;
                    hasRuntime = true;
                }
                k = rhsEnd;
                seg = rhsEnd + 1;
            }
        };
        scanBranch(thenBegin, thenEnd, thenHasAssign, thenAllConst, thenHasRuntime, thenTargets);
        scanBranch(elseBegin, elseEnd, elseHasAssign, elseAllConst, elseHasRuntime, elseTargets);
        if (!thenHasAssign || !elseHasAssign) return false;
        const bool normalSyncReset = thenAllConst && elseHasRuntime;
        const bool reversedSyncReset = elseAllConst && thenHasRuntime;
        if (!normalSyncReset && !reversedSyncReset) return false;
        for (const auto& t : thenTargets) {
            if (elseTargets.contains(t)) return true;
        }
        return false;
    };

    // Collect parameter/localparam names per file to recognize constant reset values accurately
    std::set<std::string> fileParamNames;
    for (std::size_t k = 0; k < tokens.size(); ++k) {
        if (tokens[k].text != "parameter" && tokens[k].text != "localparam") continue;
        int d = 0;
        for (auto c = k + 1; c < tokens.size(); ++c) {
            const auto& tx = tokens[c].text;
            if (d == 0 && (tx == ";" || tx == ")")) break;
            if (tx == "(" || tx == "[" || tx == "{") ++d;
            else if (tx == ")" || tx == "]" || tx == "}") --d;
            else if (d == 0 && tx == "=" && c > k + 1 &&
                     tokens[c - 1].kind == parser::HdlTokenKind::Identifier) {
                fileParamNames.insert(tokens[c - 1].text);
            }
        }
    }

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
                if (!condition) continue;
                const auto& condName = tokens[*condition].text;
                const bool isAsyncReset = eventNames.contains(condName);
                const bool isSyncReset = !isAsyncReset &&
                    isResetBranchStructure(statement, loopEnd, condName, fileParamNames);
                if (!isAsyncReset && !isSyncReset) continue;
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
    // Also track module-scoped 4-state bit vectors for parameter/localparam
    // constants so X/Z masks propagate across parameter chains and bit/part slices!
    struct ParamFourState {
        std::vector<char> bits; // LSB at index 0: '0', '1', 'x', 'z'
        unsigned fullMask{0};
    };
    struct ModuleFourStateScope {
        std::size_t begin{0};
        std::size_t end{0};
        std::map<std::string, ParamFourState> params;
    };
    std::vector<ModuleFourStateScope> fourStateScopes;
    const auto parseVerilogFourStateLiteral = [](const std::string& raw) -> std::optional<ParamFourState> {
        const auto tick = raw.find('\'');
        if (tick == std::string::npos || tick + 1 >= raw.size()) return std::nullopt;
        std::optional<std::size_t> declaredWidth;
        if (tick > 0) {
            std::string wStr;
            for (std::size_t k = 0; k < tick; ++k) if (raw[k] != '_') wStr.push_back(raw[k]);
            std::size_t w = 0;
            const auto [p, ec] = std::from_chars(wStr.data(), wStr.data() + wStr.size(), w);
            if (ec == std::errc{} && p == wStr.data() + wStr.size() && w > 0 && w <= 4096)
                declaredWidth = w;
        }
        std::size_t pos = tick + 1;
        if (pos < raw.size() && (raw[pos] == 's' || raw[pos] == 'S')) ++pos;
        if (pos >= raw.size()) return std::nullopt;
        const char base = static_cast<char>(std::tolower(static_cast<unsigned char>(raw[pos])));
        if (base != 'b' && base != 'o' && base != 'h' && base != 'd') return std::nullopt;
        std::string digits;
        for (std::size_t k = pos + 1; k < raw.size(); ++k) {
            if (raw[k] != '_') digits.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(raw[k]))));
        }
        if (digits.empty()) return std::nullopt;
        ParamFourState out;
        auto pushBitsMsbToLsb = [&](const std::string& msbStr) {
            for (auto it = msbStr.rbegin(); it != msbStr.rend(); ++it) out.bits.push_back(*it);
        };
        if (base == 'b') {
            std::string msb;
            for (char c : digits) {
                if (c == '0' || c == '1' || c == 'x' || c == 'z') msb.push_back(c);
                else if (c == '?') msb.push_back('z');
                else return std::nullopt;
            }
            pushBitsMsbToLsb(msb);
        } else if (base == 'o' || base == 'h') {
            const int bitsPerDigit = (base == 'o') ? 3 : 4;
            std::string msb;
            for (char c : digits) {
                if (c == 'x' || c == 'z' || c == '?') {
                    msb.append(static_cast<std::size_t>(bitsPerDigit), c == '?' ? 'z' : c);
                } else {
                    int val = -1;
                    if (c >= '0' && c <= '9') val = c - '0';
                    else if (base == 'h' && c >= 'a' && c <= 'f') val = 10 + (c - 'a');
                    if (val < 0 || (base == 'o' && val > 7)) return std::nullopt;
                    for (int b = bitsPerDigit - 1; b >= 0; --b) msb.push_back(((val >> b) & 1) ? '1' : '0');
                }
            }
            pushBitsMsbToLsb(msb);
        } else {
            // decimal: '?'/'z'/'x' fills entire literal if single char
            if (digits == "x" || digits == "z" || digits == "?") {
                const char fill = digits[0] == '?' ? 'z' : digits[0];
                out.bits.assign(declaredWidth.value_or(32), fill);
            } else {
                std::uint64_t val = 0;
                const auto [p, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), val);
                if (ec != std::errc{} || p != digits.data() + digits.size()) return std::nullopt;
                const std::size_t w = declaredWidth.value_or(32);
                out.bits.resize(w, '0');
                for (std::size_t b = 0; b < w && b < 64; ++b)
                    out.bits[b] = ((val >> b) & 1ULL) ? '1' : '0';
            }
        }
        if (declaredWidth) {
            const char pad = (!out.bits.empty() && (out.bits.back() == 'x' || out.bits.back() == 'z'))
                ? out.bits.back() : '0';
            if (out.bits.size() < *declaredWidth) out.bits.resize(*declaredWidth, pad);
            else if (out.bits.size() > *declaredWidth) out.bits.resize(*declaredWidth);
        }
        for (char c : out.bits) {
            if (c == 'x') out.fullMask |= 1U;
            else if (c == 'z') out.fullMask |= 2U;
        }
        return out;
    };
    const auto sliceFourState = [](const ParamFourState& state, long long hi, long long lo) -> ParamFourState {
        const long long mn = std::min(hi, lo);
        const long long mx = std::max(hi, lo);
        ParamFourState out;
        if (mn < 0 || mx - mn > 4096) return out;
        for (long long b = mn; b <= mx; ++b) {
            const char bit = (static_cast<std::size_t>(b) < state.bits.size())
                ? state.bits[static_cast<std::size_t>(b)] : '0';
            out.bits.push_back(bit);
            if (bit == 'x') out.fullMask |= 1U;
            else if (bit == 'z') out.fullMask |= 2U;
        }
        return out;
    };
    if(!vhdl) {
        for(std::size_t at=0;at<tokens.size();++at) {
            if(tokens[at].kind!=parser::HdlTokenKind::Number)continue;
            const auto states=detail::nativeVerilogLiteralStates(tokens[at].text,constantCaseModes[at]);
            if(states&&*states)encodedLiteralMasks.emplace(tokens[at].offset,*states);
        }
        for (std::size_t m = 0; m < tokens.size(); ++m) {
            if (tokens[m].kind != parser::HdlTokenKind::Identifier ||
                tokens[m].text != "module") continue;
            std::size_t mEnd = m + 1;
            while (mEnd < tokens.size() && tokens[mEnd].text != "endmodule") ++mEnd;
            ModuleFourStateScope scope{m, mEnd, {}};
            for (auto decl = m; decl < mEnd; ++decl) {
                if (tokens[decl].kind != parser::HdlTokenKind::Identifier ||
                    (tokens[decl].text != "localparam" && tokens[decl].text != "parameter")) continue;
                auto seg = decl + 1;
                int depth = 0;
                for (auto k = seg; k < mEnd; ++k) {
                    const auto& txt = tokens[k].text;
                    if (depth == 0 && (txt == ";" || txt == ")" || txt == ",")) {
                        for (auto eq = seg; eq < k; ++eq) {
                            if (tokens[eq].text == "=" && eq > seg &&
                                tokens[eq - 1].kind == parser::HdlTokenKind::Identifier) {
                                const auto& pname = tokens[eq - 1].text;
                                const auto rhsStart = eq + 1;
                                const auto rhsEnd = k;
                                if (rhsStart + 1 == rhsEnd &&
                                    tokens[rhsStart].kind == parser::HdlTokenKind::Number) {
                                    if (const auto st = parseVerilogFourStateLiteral(tokens[rhsStart].text)) {
                                        scope.params[pname] = *st;
                                    }
                                } else if (rhsStart + 1 == rhsEnd &&
                                           tokens[rhsStart].kind == parser::HdlTokenKind::Identifier) {
                                    if (const auto it = scope.params.find(tokens[rhsStart].text);
                                        it != scope.params.end()) {
                                        scope.params[pname] = it->second;
                                    }
                                } else if (rhsStart + 3 < rhsEnd &&
                                           tokens[rhsStart].kind == parser::HdlTokenKind::Identifier &&
                                           tokens[rhsStart + 1].text == "[" &&
                                           tokens[rhsEnd - 1].text == "]") {
                                    const auto it = scope.params.find(tokens[rhsStart].text);
                                    if (it != scope.params.end()) {
                                        const auto parseInt = [&](std::size_t idx) -> std::optional<long long> {
                                            if (idx >= rhsEnd || tokens[idx].kind != parser::HdlTokenKind::Number)
                                                return std::nullopt;
                                            long long v = 0;
                                            const auto [p, ec] = std::from_chars(tokens[idx].text.data(),
                                                tokens[idx].text.data() + tokens[idx].text.size(), v);
                                            if (ec != std::errc{} || p != tokens[idx].text.data() + tokens[idx].text.size())
                                                return std::nullopt;
                                            return v;
                                        };
                                        if (rhsEnd == rhsStart + 4) {
                                            if (const auto idx = parseInt(rhsStart + 2))
                                                scope.params[pname] = sliceFourState(it->second, *idx, *idx);
                                        } else if (rhsEnd == rhsStart + 6) {
                                            const auto l = parseInt(rhsStart + 2);
                                            const auto r = parseInt(rhsStart + 4);
                                            if (l && r) {
                                                if (tokens[rhsStart + 3].text == ":")
                                                    scope.params[pname] = sliceFourState(it->second, *l, *r);
                                                else if (tokens[rhsStart + 3].text == "+:" && *r > 0)
                                                    scope.params[pname] = sliceFourState(it->second, *l + *r - 1, *l);
                                                else if (tokens[rhsStart + 3].text == "-:" && *r > 0)
                                                    scope.params[pname] = sliceFourState(it->second, *l, *l - *r + 1);
                                            }
                                        }
                                    }
                                }
                                break;
                            }
                        }
                        if (txt == ";" || txt == ")") break;
                        seg = k + 1;
                        continue;
                    }
                    if (txt == "(" || txt == "[" || txt == "{") ++depth;
                    else if (txt == ")" || txt == "]" || txt == "}") --depth;
                }
            }
            fourStateScopes.push_back(std::move(scope));
            m = mEnd;
        }
    }
    const auto findParamFourState = [&](const parser::HdlToken& token) -> const ParamFourState* {
        if (token.kind != parser::HdlTokenKind::Identifier || fourStateScopes.empty()) return nullptr;
        for (const auto& sc : fourStateScopes) {
            if (sc.begin < tokens.size() && sc.end <= tokens.size() &&
                token.offset >= tokens[sc.begin].offset &&
                (sc.end == tokens.size() || token.offset <= tokens[sc.end].offset)) {
                const auto it = sc.params.find(token.text);
                return it == sc.params.end() ? nullptr : &it->second;
            }
        }
        return nullptr;
    };
    const auto encodedUnknownMask=[&](const parser::HdlToken& token) {
        if (const auto found = encodedLiteralMasks.find(token.offset); found != encodedLiteralMasks.end())
            return found->second;
        if (const auto* pst = findParamFourState(token))
            return pst->fullMask;
        return 0U;
    };
    const auto sliceUnknownMask = [&](const parser::HdlToken& token, long long hi, long long lo)
        -> std::optional<unsigned> {
        const auto* pst = findParamFourState(token);
        if (!pst) return std::nullopt;
        return sliceFourState(*pst, hi, lo).fullMask;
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
                 tokens, 0, tokens.size(), encodedUnknownMask, relationFilter, sliceUnknownMask)) {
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
