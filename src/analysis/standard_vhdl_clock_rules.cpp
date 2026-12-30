#include "analysis/standard_evaluator_internal.h"
#include "analysis/rtl_ir.h"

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
void checkVhdlMultipleEventControls(
    AnalysisResult& result, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens) {
    const auto is = [](const parser::HdlToken& token, std::string_view value) {
        return ir::asciiEqualInsensitive(token.text, value);
    };
    for (std::size_t process = 0; process < tokens.size(); ++process) {
        if (!is(tokens[process], "process") ||
            (process > 0 && is(tokens[process - 1], "end"))) continue;
        std::size_t processEnd = process + 1;
        while (processEnd + 1 < tokens.size() &&
               !(is(tokens[processEnd], "end") &&
                 is(tokens[processEnd + 1], "process"))) ++processEnd;
        if (processEnd + 1 >= tokens.size()) continue;

        std::vector<std::size_t> events;
        for (std::size_t token = process + 1; token < processEnd; ++token) {
            const bool eventAttribute = token >= process + 3 &&
                is(tokens[token], "event") && tokens[token - 1].text == "'" &&
                tokens[token - 2].kind == parser::HdlTokenKind::Identifier;
            const bool edgeFunction =
                (is(tokens[token], "rising_edge") ||
                 is(tokens[token], "falling_edge")) &&
                token + 1 < processEnd && tokens[token + 1].text == "(";
            if (eventAttribute || edgeFunction) events.push_back(token);
        }
        for (std::size_t event = 1; event < events.size(); ++event) {
            const auto& token = tokens[events[event]];
            emit(result, "GJB9765.4.4.d", source, token.line, token.column,
                 "同一进程中出现第二个或后续 event control 段");
        }
        process = processEnd + 1;
    }
}

void checkVhdlCombinationalIfElse(
    AnalysisResult& result, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens) {
    const auto is = [](const parser::HdlToken& token, std::string_view value) {
        return ir::asciiEqualInsensitive(token.text, value);
    };
    const auto checkIfRange = [&](std::size_t begin, std::size_t end) {
        struct IfFrame {
            std::size_t token{};
            bool hasElse{};
        };
        std::vector<IfFrame> stack;
        for (std::size_t token = begin; token < end; ++token) {
            const auto word = lower(tokens[token].text);
            if (word == "if") {
                if (token > begin && is(tokens[token - 1], "end")) {
                    if (stack.empty()) continue;
                    const auto frame = stack.back();
                    stack.pop_back();
                    if (!frame.hasElse)
                        emit(result, "GJB9765.4.8.d", source,
                             tokens[frame.token].line, tokens[frame.token].column,
                             "组合逻辑中的 if 语句缺少最终 else 分支");
                    continue;
                }
                bool statement = false;
                int parentheses = 0;
                for (std::size_t cursor = token + 1; cursor < end; ++cursor) {
                    if (tokens[cursor].text == "(") ++parentheses;
                    else if (tokens[cursor].text == ")" && parentheses > 0) --parentheses;
                    if (parentheses != 0) continue;
                    const auto marker = lower(tokens[cursor].text);
                    if (marker == "then") {
                        statement = true;
                        break;
                    }
                    if (marker == "generate" || tokens[cursor].text == ";") break;
                }
                if (statement) stack.push_back({token, false});
                continue;
            }
            if (word == "else" && !stack.empty()) {
                bool conditionalAssignment = false;
                for (auto cursor = token; cursor > begin;) {
                    --cursor;
                    if (tokens[cursor].text == ";" ||
                        is(tokens[cursor], "then") || is(tokens[cursor], "elsif") ||
                        is(tokens[cursor], "else")) break;
                    if (is(tokens[cursor], "when")) {
                        conditionalAssignment = true;
                        break;
                    }
                }
                if (!conditionalAssignment) stack.back().hasElse = true;
            }
        }
    };
    for (std::size_t process = 0; process < tokens.size(); ++process) {
        if (!is(tokens[process], "process") ||
            (process > 0 && is(tokens[process - 1], "end"))) continue;
        std::size_t processEnd = process + 1;
        while (processEnd + 1 < tokens.size() &&
               !(is(tokens[processEnd], "end") &&
                 is(tokens[processEnd + 1], "process"))) ++processEnd;
        if (processEnd + 1 >= tokens.size()) continue;

        bool sequential = false;
        for (std::size_t token = process + 1; token < processEnd; ++token) {
            const bool edgeFunction =
                (is(tokens[token], "rising_edge") ||
                 is(tokens[token], "falling_edge")) &&
                token + 1 < processEnd && tokens[token + 1].text == "(";
            const bool eventAttribute = token >= process + 3 &&
                is(tokens[token], "event") && tokens[token - 1].text == "'" &&
                tokens[token - 2].kind == parser::HdlTokenKind::Identifier;
            if (edgeFunction || eventAttribute) {
                sequential = true;
                break;
            }
        }
        if (sequential) {
            process = processEnd + 1;
            continue;
        }
        checkIfRange(process + 1, processEnd);
        // Malformed or unsupported IF trees remain unreported rather than
        // being treated as proven violations.
        process = processEnd + 1;
    }

    for (std::size_t start = 0; start + 1 < tokens.size(); ++start) {
        const auto kind = lower(tokens[start].text);
        const bool identifierDesignator =
            tokens[start + 1].kind == parser::HdlTokenKind::Identifier;
        const bool operatorDesignator = kind == "function" &&
            tokens[start + 1].kind == parser::HdlTokenKind::String;
        if ((kind != "function" && kind != "procedure") ||
            (start > 0 && is(tokens[start - 1], "end")) ||
            (!identifierDesignator && !operatorDesignator)) continue;
        const auto name = lower(tokens[start + 1].text);

        std::size_t bodyMarker = tokens.size();
        int parentheses = 0;
        for (std::size_t cursor = start + 2; cursor < tokens.size(); ++cursor) {
            if (tokens[cursor].text == "(") ++parentheses;
            else if (tokens[cursor].text == ")" && parentheses > 0) --parentheses;
            if (parentheses != 0) continue;
            if (is(tokens[cursor], "is")) {
                bodyMarker = cursor;
                break;
            }
            if (tokens[cursor].text == ";") break;
        }
        if (bodyMarker == tokens.size()) continue;

        struct SubprogramFrame {
            std::string kind;
            std::string name;
        };
        std::vector<SubprogramFrame> nested;
        std::size_t bodyBegin = tokens.size();
        for (std::size_t cursor = bodyMarker + 1; cursor < tokens.size(); ++cursor) {
            const auto word = lower(tokens[cursor].text);
            if ((word == "function" || word == "procedure") &&
                (cursor == 0 || !is(tokens[cursor - 1], "end")) &&
                cursor + 1 < tokens.size()) {
                const bool nestedIdentifier =
                    tokens[cursor + 1].kind == parser::HdlTokenKind::Identifier;
                const bool nestedOperator = word == "function" &&
                    tokens[cursor + 1].kind == parser::HdlTokenKind::String;
                if (nestedIdentifier || nestedOperator) {
                    int nestedParentheses = 0;
                    bool hasBody = false;
                    for (std::size_t look = cursor + 2; look < tokens.size(); ++look) {
                        if (tokens[look].text == "(") ++nestedParentheses;
                        else if (tokens[look].text == ")" && nestedParentheses > 0)
                            --nestedParentheses;
                        if (nestedParentheses != 0) continue;
                        if (is(tokens[look], "is")) {
                            hasBody = true;
                            break;
                        }
                        if (tokens[look].text == ";") break;
                    }
                    if (hasBody)
                        nested.push_back({word, lower(tokens[cursor + 1].text)});
                }
                continue;
            }
            if (word == "end" && !nested.empty() && cursor + 1 < tokens.size()) {
                const auto ended = lower(tokens[cursor + 1].text);
                if (ended == "if" || ended == "case" || ended == "loop" ||
                    ended == "process" || ended == "generate" || ended == "block" ||
                    ended == "record") continue;
                if (ended == nested.back().kind || ended == nested.back().name ||
                    tokens[cursor + 1].text == ";") {
                    nested.pop_back();
                    continue;
                }
            }
            if (word == "begin" && nested.empty()) {
                bodyBegin = cursor;
                break;
            }
            if (word == "end" && nested.empty()) break;
        }
        if (bodyBegin == tokens.size()) continue;

        std::size_t bodyEnd = tokens.size();
        for (std::size_t cursor = bodyBegin + 1; cursor + 1 < tokens.size(); ++cursor) {
            if (!is(tokens[cursor], "end")) continue;
            const auto ended = lower(tokens[cursor + 1].text);
            if (ended == "if" || ended == "case" || ended == "loop" ||
                ended == "process" || ended == "generate" || ended == "block" ||
                ended == "record") continue;
            const bool explicitKind = ended == kind;
            const bool named = ended == name && cursor + 2 < tokens.size() &&
                               tokens[cursor + 2].text == ";";
            const bool bare = tokens[cursor + 1].text == ";";
            if (explicitKind || named || bare) {
                bodyEnd = cursor;
                break;
            }
        }
        if (bodyEnd == tokens.size()) continue;
        checkIfRange(bodyBegin + 1, bodyEnd);
    }
}

void checkVhdlNativeLatchRisks(
    AnalysisResult& result, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens) {
    const auto is = [](const parser::HdlToken& token, std::string_view value) {
        return ir::asciiEqualInsensitive(token.text, value);
    };
    const auto assignments = [&](std::size_t begin, std::size_t end) {
        std::set<std::string> names;
        for (auto token = begin; token < end && token + 1 < tokens.size(); ++token) {
            if (tokens[token].kind != parser::HdlTokenKind::Identifier ||
                (tokens[token + 1].text != "<=" && tokens[token + 1].text != ":="))
                continue;
            names.insert(lower(tokens[token].text));
        }
        return names;
    };
    const auto statementIf = [&](std::size_t token, std::size_t limit) {
        if (!is(tokens[token], "if") || (token > 0 && is(tokens[token - 1], "end")))
            return false;
        int parentheses = 0;
        for (auto cursor = token + 1; cursor < limit; ++cursor) {
            if (tokens[cursor].text == "(") ++parentheses;
            else if (tokens[cursor].text == ")" && parentheses > 0) --parentheses;
            if (parentheses != 0) continue;
            if (is(tokens[cursor], "then")) return true;
            if (is(tokens[cursor], "generate") || tokens[cursor].text == ";") return false;
        }
        return false;
    };
    const auto matchingEnd = [&](std::size_t start, std::size_t limit,
                                 std::string_view kind) -> std::optional<std::size_t> {
        int depth = 1;
        for (auto cursor = start + 1; cursor + 1 < limit; ++cursor) {
            const bool opens = kind == "if" ? statementIf(cursor, limit) :
                is(tokens[cursor], kind) &&
                (cursor == 0 || !is(tokens[cursor - 1], "end"));
            if (opens) ++depth;
            if (is(tokens[cursor], "end") && is(tokens[cursor + 1], kind) && --depth == 0)
                return cursor;
        }
        return std::nullopt;
    };
    struct Branch {
        std::size_t marker{};
        std::size_t begin{};
        std::size_t end{};
        bool fallback{};
    };
    const auto reportMissing = [&](const std::vector<Branch>& branches,
                                   std::string_view construct) {
        std::set<std::string> all;
        std::vector<std::set<std::string>> perBranch;
        for (const auto& branch : branches) {
            perBranch.push_back(assignments(branch.begin, branch.end));
            all.insert(perBranch.back().begin(), perBranch.back().end());
        }
        for (std::size_t branch = 0; branch < branches.size(); ++branch) {
            for (const auto& name : all) {
                if (perBranch[branch].contains(name)) continue;
                emit(result, "GJB9765.4.2.f", source,
                     tokens[branches[branch].marker].line,
                     tokens[branches[branch].marker].column,
                     std::string(construct) +
                         (branches[branch].fallback ? " 默认分支未赋值：" : " 分支未赋值：") +
                         name);
            }
        }
    };

    for (std::size_t process = 0; process < tokens.size(); ++process) {
        if (!is(tokens[process], "process") ||
            (process > 0 && is(tokens[process - 1], "end"))) continue;
        std::size_t processEnd = process + 1;
        while (processEnd + 1 < tokens.size() &&
               !(is(tokens[processEnd], "end") &&
                 is(tokens[processEnd + 1], "process"))) ++processEnd;
        if (processEnd + 1 >= tokens.size()) continue;
        bool sequential = false;
        for (auto token = process + 1; token < processEnd; ++token) {
            const bool edgeFunction =
                (is(tokens[token], "rising_edge") || is(tokens[token], "falling_edge")) &&
                token + 1 < processEnd && tokens[token + 1].text == "(";
            const bool eventAttribute = token >= process + 3 && is(tokens[token], "event") &&
                tokens[token - 1].text == "'" &&
                tokens[token - 2].kind == parser::HdlTokenKind::Identifier;
            if (edgeFunction || eventAttribute) { sequential = true; break; }
        }
        if (sequential) { process = processEnd + 1; continue; }

        for (auto token = process + 1; token < processEnd; ++token) {
            if (statementIf(token, processEnd)) {
                const auto finish = matchingEnd(token, processEnd, "if");
                if (!finish) continue;
                auto thenToken = token + 1;
                while (thenToken < *finish && !is(tokens[thenToken], "then")) ++thenToken;
                if (thenToken == *finish) continue;
                std::vector<Branch> branches{{token, thenToken + 1, *finish, false}};
                int depth = 0;
                bool hasElse = false;
                for (auto cursor = thenToken + 1; cursor < *finish; ++cursor) {
                    if (statementIf(cursor, *finish)) { ++depth; continue; }
                    if (is(tokens[cursor], "end") && cursor + 1 < *finish &&
                        is(tokens[cursor + 1], "if")) { if (depth > 0) --depth; continue; }
                    if (depth != 0 || (!is(tokens[cursor], "elsif") &&
                                       !is(tokens[cursor], "else"))) continue;
                    branches.back().end = cursor;
                    if (is(tokens[cursor], "else")) {
                        hasElse = true;
                        branches.push_back({cursor, cursor + 1, *finish, true});
                    } else {
                        auto branchThen = cursor + 1;
                        while (branchThen < *finish && !is(tokens[branchThen], "then"))
                            ++branchThen;
                        if (branchThen == *finish) break;
                        branches.push_back({cursor, branchThen + 1, *finish, false});
                        cursor = branchThen;
                    }
                }
                reportMissing(branches, "IF");
                if (!hasElse)
                    emit(result, "GJB9765.4.2.f", source,
                         tokens[token].line, tokens[token].column,
                         "组合过程中的 IF 语句缺少最终 ELSE 分支");
                continue;
            }
            if (is(tokens[token], "case") &&
                (token == 0 || !is(tokens[token - 1], "end"))) {
                const auto finish = matchingEnd(token, processEnd, "case");
                if (!finish) continue;
                std::vector<Branch> branches;
                int depth = 0;
                for (auto cursor = token + 1; cursor < *finish; ++cursor) {
                    if (is(tokens[cursor], "case") &&
                        (cursor == 0 || !is(tokens[cursor - 1], "end"))) {
                        ++depth;
                        continue;
                    }
                    if (is(tokens[cursor], "end") && cursor + 1 < *finish &&
                        is(tokens[cursor + 1], "case")) { if (depth > 0) --depth; continue; }
                    if (depth != 0 || !is(tokens[cursor], "when")) continue;
                    if (!branches.empty()) branches.back().end = cursor;
                    auto arrow = cursor + 1;
                    bool others = false;
                    while (arrow < *finish && tokens[arrow].text != "=>") {
                        if (is(tokens[arrow], "others")) others = true;
                        ++arrow;
                    }
                    if (arrow == *finish) break;
                    branches.push_back({cursor, arrow + 1, *finish, others});
                    cursor = arrow;
                }
                if (!branches.empty()) {
                    reportMissing(branches, "CASE");
                    if (!std::ranges::any_of(branches, [](const auto& branch) {
                            return branch.fallback;
                        }))
                        emit(result, "GJB9765.4.2.f", source,
                             tokens[token].line, tokens[token].column,
                             "组合过程中的 CASE 语句缺少 OTHERS 分支");
                }
                continue;
            }
            if (tokens[token].kind != parser::HdlTokenKind::Identifier ||
                token + 1 >= processEnd || tokens[token + 1].text != "<=") continue;
            auto end = token + 2;
            while (end < processEnd && tokens[end].text != ";") ++end;
            std::optional<std::size_t> when;
            std::optional<std::size_t> otherwise;
            int parentheses = 0;
            for (auto cursor = token + 2; cursor < end; ++cursor) {
                if (tokens[cursor].text == "(") ++parentheses;
                else if (tokens[cursor].text == ")" && parentheses > 0) --parentheses;
                if (parentheses != 0) continue;
                if (is(tokens[cursor], "when")) when = cursor;
                else if (is(tokens[cursor], "else")) otherwise = cursor;
            }
            if (!when) { token = end; continue; }
            if (!otherwise) {
                emit(result, "GJB9765.4.2.f", source,
                     tokens[token].line, tokens[token].column,
                     "条件赋值语句缺少 ELSE 分支");
            } else if (*otherwise + 2 == end &&
                       tokens[*otherwise + 1].kind == parser::HdlTokenKind::Identifier &&
                       lower(tokens[*otherwise + 1].text) == lower(tokens[token].text)) {
                emit(result, "GJB9765.4.2.f", source,
                     tokens[token].line, tokens[token].column,
                     "条件赋值语句的 ELSE 分支保持目标原值：" + tokens[token].text);
            }
            token = end;
        }
        process = processEnd + 1;
    }
}

void checkVhdlStaticCaseChoices(
    AnalysisResult& result, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens) {
    struct VhdlChoiceScope {
        std::string entity;
        std::size_t begin{};
        std::size_t end{};
        std::set<std::string> runtimeNames;
        std::set<std::string> staticNames;
    };
    std::vector<VhdlChoiceScope> scopes;
    for (std::size_t token = 0; token + 3 < tokens.size(); ++token) {
        if (lower(tokens[token].text) != "architecture" ||
            lower(tokens[token + 2].text) != "of" ||
            tokens[token + 3].kind != parser::HdlTokenKind::Identifier) continue;
        const auto architectureName = lower(tokens[token + 1].text);
        auto end = token + 4;
        std::optional<std::size_t> bareEnd;
        bool foundEnd = false;
        while (end + 1 < tokens.size()) {
            if (lower(tokens[end].text) == "end") {
                const auto endKind = lower(tokens[end + 1].text);
                if (endKind == "architecture" || endKind == architectureName) {
                    foundEnd = true;
                    break;
                }
                if (tokens[end + 1].text == ";") bareEnd = end;
            }
            const auto beginsNextUnit =
                (lower(tokens[end].text) == "entity" ||
                 lower(tokens[end].text) == "architecture") &&
                (end == 0 || lower(tokens[end - 1].text) != "end");
            if (beginsNextUnit && bareEnd) {
                end = *bareEnd;
                foundEnd = true;
                break;
            }
            ++end;
        }
        if (!foundEnd && bareEnd) end = *bareEnd;
        if (end + 1 < tokens.size()) end += 2;
        scopes.push_back({lower(tokens[token + 3].text), token,
                          std::min(end, tokens.size()), {}, {}});
        token = end == 0 ? token : end - 1;
    }
    const auto scopeAt = [&](std::size_t token) -> VhdlChoiceScope* {
        const auto found = std::ranges::find_if(scopes, [&](const auto& scope) {
            return token >= scope.begin && token < scope.end;
        });
        return found == scopes.end() ? nullptr : &*found;
    };
    for (const auto& unit : result.structure) {
        if (unit.kind != parser::DesignUnitKind::VhdlEntity ||
            unit.location.file.lexically_normal() != source.path().lexically_normal()) continue;
        for (auto& scope : scopes) {
            if (scope.entity != lower(unit.name)) continue;
            for (const auto& port : unit.ports)
                scope.runtimeNames.insert(lower(port.name));
            for (const auto& parameter : unit.parameters)
                scope.staticNames.insert(lower(parameter.name));
        }
    }
    for (const auto& object : collectVhdlNamedObjects(source, tokens)) {
        auto* scope = scopeAt(object.token);
        if (!scope) continue;
        const auto name = lower(tokens[object.token].text);
        if (object.category == VhdlNameCategory::Signal ||
            object.category == VhdlNameCategory::Variable)
            scope->runtimeNames.insert(name);
        else if (object.category == VhdlNameCategory::Constant)
            scope->staticNames.insert(name);
    }

    // Recover the proven enum-literal producer shape. Enumeration literals
    // are locally static choices even though their lexical kind is Identifier.
    for (std::size_t type = 0; type + 3 < tokens.size(); ++type) {
        if (lower(tokens[type].text) != "type" ||
            lower(tokens[type + 2].text) != "is" || tokens[type + 3].text != "(")
            continue;
        const auto close = closeParen(tokens, type + 3);
        if (close == tokens.size()) continue;
        auto* scope = scopeAt(type);
        if (!scope) { type = close; continue; }
        for (auto literal = type + 4; literal < close; ++literal)
            if (tokens[literal].kind == parser::HdlTokenKind::Identifier)
                scope->staticNames.insert(lower(tokens[literal].text));
        type = close;
    }
    for (auto& scope : scopes) {
        scope.staticNames.insert("true");
        scope.staticNames.insert("false");
    }

    const auto checkChoice = [&](std::size_t begin, std::size_t end) {
        const auto* scope = scopeAt(begin);
        if (!scope) return;
        for (auto token = begin; token < end; ++token) {
            if (tokens[token].kind != parser::HdlTokenKind::Identifier) continue;
            const auto name = lower(tokens[token].text);
            if (name == "others" || name == "to" || name == "downto" ||
                scope->staticNames.contains(name) || !scope->runtimeNames.contains(name)) continue;
            emit(result, "GJB9765.4.8.b", source,
                 tokens[token].line, tokens[token].column,
                 "CASE/SELECT 选择项使用了运行时变量或信号：" + tokens[token].text);
            break; // Native helper emits at most once for one choice expression.
        }
    };

    std::vector<std::size_t> caseStack;
    for (std::size_t token = 0; token < tokens.size(); ++token) {
        const auto word = lower(tokens[token].text);
        if (word == "case" && (token == 0 || lower(tokens[token - 1].text) != "end")) {
            bool sequential = false;
            for (auto cursor = token + 1; cursor < tokens.size(); ++cursor) {
                const auto marker = lower(tokens[cursor].text);
                if (marker == "is") { sequential = true; break; }
                if (marker == "generate" || tokens[cursor].text == ";") break;
            }
            if (sequential) caseStack.push_back(token);
            continue;
        }
        if (word == "end" && token + 1 < tokens.size() &&
            lower(tokens[token + 1].text) == "case") {
            if (!caseStack.empty()) caseStack.pop_back();
            ++token;
            continue;
        }
        if (word != "when" || caseStack.empty()) continue;
        auto arrow = token + 1;
        while (arrow < tokens.size() && tokens[arrow].text != "=>" &&
               tokens[arrow].text != ";") ++arrow;
        if (arrow < tokens.size() && tokens[arrow].text == "=>")
            checkChoice(token + 1, arrow);
    }

    // Selected signal assignments are represented by a separate native root
    // (0xb7), so scan only statements with an explicit WITH ... SELECT header.
    for (std::size_t with = 0; with < tokens.size(); ++with) {
        if (lower(tokens[with].text) != "with") continue;
        auto end = with + 1;
        auto select = tokens.size();
        for (; end < tokens.size() && tokens[end].text != ";"; ++end)
            if (lower(tokens[end].text) == "select") select = end;
        if (select == tokens.size() || end == tokens.size()) continue;
        for (auto token = select + 1; token < end; ++token) {
            if (lower(tokens[token].text) != "when") continue;
            auto choiceEnd = token + 1;
            int parentheses = 0;
            for (; choiceEnd < end; ++choiceEnd) {
                if (tokens[choiceEnd].text == "(") ++parentheses;
                else if (tokens[choiceEnd].text == ")" && parentheses > 0) --parentheses;
                else if (tokens[choiceEnd].text == "," && parentheses == 0) break;
            }
            checkChoice(token + 1, choiceEnd);
            token = choiceEnd;
        }
        with = end;
    }
}

void checkVhdlForVariableWrites(
    AnalysisResult& result, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens) {
    std::set<std::pair<std::size_t, std::string>> reported;
    for (std::size_t token = 0; token < tokens.size(); ++token) {
        const auto word = lower(tokens[token].text);
        if (word != "for" || token + 2 >= tokens.size() ||
            tokens[token + 1].kind != parser::HdlTokenKind::Identifier ||
            lower(tokens[token + 2].text) != "in") continue;
        auto loop = token + 3;
        for (; loop < tokens.size(); ++loop) {
            const auto marker = lower(tokens[loop].text);
            if (marker == "loop" || marker == "generate" || tokens[loop].text == ";")
                break;
        }
        if (loop == tokens.size() || lower(tokens[loop].text) != "loop") continue;
        int depth = 1;
        auto end = loop + 1;
        for (; end < tokens.size(); ++end) {
            const auto marker = lower(tokens[end].text);
            if (marker == "loop" &&
                (end == 0 || lower(tokens[end - 1].text) != "end")) ++depth;
            else if (marker == "end" && end + 1 < tokens.size() &&
                     lower(tokens[end + 1].text) == "loop") {
                if (--depth == 0) break;
            }
        }
        if (end == tokens.size()) continue;
        const auto loopName = lower(tokens[token + 1].text);
        for (auto body = loop + 1; body + 1 < end; ++body) {
            if (tokens[body].kind != parser::HdlTokenKind::Identifier ||
                tokens[body + 1].text != ":=" ||
                lower(tokens[body].text) != loopName ||
                !reported.emplace(tokens[body].offset, loopName).second) continue;
            emit(result, "GJB9765.4.7.b", source,
                 tokens[body].line, tokens[body].column,
                 "禁止在 FOR 循环体内修改循环变量：" + tokens[body].text);
        }
    }
}

void checkVhdlConstantStaticInitializers(
    AnalysisResult& result, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens) {
    struct DesignRootRange {
        std::string name;
        std::string entity;
        std::size_t begin{};
        std::size_t declarationsBegin{};
        std::size_t bodyBegin{};
        std::size_t end{};
        bool requiresArchitectureBody{true};
    };

    std::map<std::string, std::set<std::string>> entityPorts;
    std::map<std::string, std::set<std::string>> entityGenerics;
    for (const auto& unit : result.structure) {
        if (unit.kind != parser::DesignUnitKind::VhdlEntity ||
            unit.location.file.lexically_normal() != source.path().lexically_normal()) continue;
        auto& ports = entityPorts[lower(unit.name)];
        for (const auto& port : unit.ports) ports.insert(lower(port.name));
        auto& generics = entityGenerics[lower(unit.name)];
        for (const auto& parameter : unit.parameters) generics.insert(lower(parameter.name));
    }

    std::vector<DesignRootRange> roots;
    for (std::size_t index = 0; index + 3 < tokens.size(); ++index) {
        if (lower(tokens[index].text) != "architecture" ||
            (index > 0 && lower(tokens[index - 1].text) == "end") ||
            lower(tokens[index + 2].text) != "of") continue;
        DesignRootRange range;
        range.name = lower(tokens[index + 1].text);
        range.entity = lower(tokens[index + 3].text);
        range.begin = index;
        range.end = tokens.size();
        std::vector<std::string> subprogramNames;
        std::vector<std::string> localPackageNames;
        for (auto cursor = index + 4; cursor < tokens.size(); ++cursor) {
            const auto word = lower(tokens[cursor].text);
            if ((word == "function" || word == "procedure") &&
                (cursor == 0 || lower(tokens[cursor - 1].text) != "end")) {
                auto marker = cursor + 1;
                int parentheses = 0;
                for (; marker < tokens.size(); ++marker) {
                    if (tokens[marker].text == "(") ++parentheses;
                    else if (tokens[marker].text == ")" && parentheses > 0) --parentheses;
                    else if (parentheses == 0 &&
                             (lower(tokens[marker].text) == "is" ||
                              tokens[marker].text == ";")) break;
                }
                if (marker < tokens.size() && lower(tokens[marker].text) == "is")
                    subprogramNames.push_back(lower(tokens[cursor + 1].text));
                continue;
            }
            if (word == "package" &&
                (cursor == 0 || lower(tokens[cursor - 1].text) != "end")) {
                const auto nameToken = cursor + 1 < tokens.size() &&
                    lower(tokens[cursor + 1].text) == "body" ? cursor + 2 : cursor + 1;
                auto marker = nameToken + 1;
                while (marker < tokens.size() && lower(tokens[marker].text) != "is" &&
                       tokens[marker].text != ";") ++marker;
                if (marker + 1 < tokens.size() && lower(tokens[marker].text) == "is" &&
                    lower(tokens[marker + 1].text) != "new")
                    localPackageNames.push_back(lower(tokens[nameToken].text));
                continue;
            }
            if (word == "end" && cursor + 1 < tokens.size()) {
                const auto next = lower(tokens[cursor + 1].text);
                if (!subprogramNames.empty() &&
                    (next == "function" || next == "procedure" ||
                     next == subprogramNames.back() || tokens[cursor + 1].text == ";")) {
                    subprogramNames.pop_back();
                    continue;
                }
                if (!localPackageNames.empty() &&
                    (next == "package" || next == localPackageNames.back() ||
                     tokens[cursor + 1].text == ";")) {
                    localPackageNames.pop_back();
                    continue;
                }
                if (next != "architecture" && next != range.name &&
                    tokens[cursor + 1].text != ";") continue;
                auto semicolon = cursor + 2;
                while (semicolon < tokens.size() && tokens[semicolon].text != ";")
                    ++semicolon;
                if (tokens[cursor + 1].text == ";") semicolon = cursor + 1;
                range.end = semicolon < tokens.size() ? semicolon + 1 : cursor;
                break;
            }
            if (word == "architecture" &&
                (cursor == 0 || lower(tokens[cursor - 1].text) != "end")) {
                range.end = cursor;
                break;
            }
        }
        range.declarationsBegin = index + 4;
        while (range.declarationsBegin < range.end &&
               lower(tokens[range.declarationsBegin].text) != "is")
            ++range.declarationsBegin;
        if (range.declarationsBegin == range.end) continue;
        ++range.declarationsBegin;

        // Do not mistake a function/procedure body's BEGIN for the enclosing
        // architecture BEGIN. Forward declarations end at ';' before 'is'.
        std::vector<std::string> bodySubprogramNames;
        range.bodyBegin = range.end;
        for (auto cursor = range.declarationsBegin; cursor < range.end; ++cursor) {
            const auto word = lower(tokens[cursor].text);
            if ((word == "function" || word == "procedure") &&
                (cursor == 0 || lower(tokens[cursor - 1].text) != "end")) {
                auto marker = cursor + 1;
                int parentheses = 0;
                for (; marker < range.end; ++marker) {
                    if (tokens[marker].text == "(") ++parentheses;
                    else if (tokens[marker].text == ")" && parentheses > 0) --parentheses;
                    else if (parentheses == 0 &&
                             (lower(tokens[marker].text) == "is" ||
                              tokens[marker].text == ";")) break;
                }
                if (marker < range.end && lower(tokens[marker].text) == "is")
                    bodySubprogramNames.push_back(lower(tokens[cursor + 1].text));
                continue;
            }
            if (word == "end" && cursor + 1 < range.end &&
                !bodySubprogramNames.empty() &&
                (lower(tokens[cursor + 1].text) == "function" ||
                 lower(tokens[cursor + 1].text) == "procedure" ||
                 lower(tokens[cursor + 1].text) == bodySubprogramNames.back() ||
                 tokens[cursor + 1].text == ";")) {
                bodySubprogramNames.pop_back();
                continue;
            }
            if (word == "begin" && bodySubprogramNames.empty()) {
                range.bodyBegin = cursor;
                break;
            }
        }
        roots.push_back(range);
        index = range.end == 0 ? index : range.end - 1;
    }

    // The native entry takes the first AST root from every input record and has
    // no AST_ARCHITECTURE type gate. Preserve that root lifecycle for top-level
    // package specifications and package bodies, while excluding local packages
    // already contained by an architecture/package root and package instances.
    for (std::size_t index = 0; index + 2 < tokens.size(); ++index) {
        if (lower(tokens[index].text) != "package" ||
            (index > 0 && lower(tokens[index - 1].text) == "end")) continue;
        if (std::ranges::any_of(roots, [index](const auto& root) {
                return root.begin < index && index < root.end;
            })) continue;
        const bool isBody = lower(tokens[index + 1].text) == "body";
        const auto nameToken = index + (isBody ? 2U : 1U);
        if (nameToken >= tokens.size() ||
            tokens[nameToken].kind != parser::HdlTokenKind::Identifier) continue;
        auto isToken = nameToken + 1;
        while (isToken < tokens.size() && lower(tokens[isToken].text) != "is" &&
               tokens[isToken].text != ";") ++isToken;
        if (isToken >= tokens.size() || lower(tokens[isToken].text) != "is" ||
            (isToken + 1 < tokens.size() && lower(tokens[isToken + 1].text) == "new"))
            continue;

        DesignRootRange range;
        range.name = lower(tokens[nameToken].text);
        range.begin = index;
        range.declarationsBegin = isToken + 1;
        range.bodyBegin = range.declarationsBegin;
        range.end = tokens.size();
        range.requiresArchitectureBody = false;
        std::vector<std::string> subprogramNames;
        std::vector<std::string> localPackageNames;
        for (auto cursor = range.declarationsBegin; cursor < tokens.size(); ++cursor) {
            const auto word = lower(tokens[cursor].text);
            if ((word == "function" || word == "procedure") &&
                (cursor == 0 || lower(tokens[cursor - 1].text) != "end")) {
                auto marker = cursor + 1;
                int parentheses = 0;
                for (; marker < tokens.size(); ++marker) {
                    if (tokens[marker].text == "(") ++parentheses;
                    else if (tokens[marker].text == ")" && parentheses > 0) --parentheses;
                    else if (parentheses == 0 &&
                             (lower(tokens[marker].text) == "is" ||
                              tokens[marker].text == ";")) break;
                }
                if (marker < tokens.size() && lower(tokens[marker].text) == "is")
                    subprogramNames.push_back(lower(tokens[cursor + 1].text));
                continue;
            }
            if (word == "package" &&
                (cursor == 0 || lower(tokens[cursor - 1].text) != "end")) {
                const auto localNameToken = cursor + 1 < tokens.size() &&
                    lower(tokens[cursor + 1].text) == "body" ? cursor + 2 : cursor + 1;
                auto marker = localNameToken + 1;
                while (marker < tokens.size() && lower(tokens[marker].text) != "is" &&
                       tokens[marker].text != ";") ++marker;
                if (marker + 1 < tokens.size() && lower(tokens[marker].text) == "is" &&
                    lower(tokens[marker + 1].text) != "new")
                    localPackageNames.push_back(lower(tokens[localNameToken].text));
                continue;
            }
            if (word != "end" || cursor + 1 >= tokens.size()) continue;
            const auto next = lower(tokens[cursor + 1].text);
            if (!subprogramNames.empty() &&
                (next == "function" || next == "procedure" ||
                 next == subprogramNames.back() || tokens[cursor + 1].text == ";")) {
                subprogramNames.pop_back();
                continue;
            }
            if (!localPackageNames.empty() &&
                (next == "package" || next == localPackageNames.back() ||
                 tokens[cursor + 1].text == ";")) {
                localPackageNames.pop_back();
                continue;
            }
            if (next != "package" && next != range.name &&
                tokens[cursor + 1].text != ";") continue;
            auto semicolon = cursor + 2;
            while (semicolon < tokens.size() && tokens[semicolon].text != ";")
                ++semicolon;
            if (tokens[cursor + 1].text == ";") semicolon = cursor + 1;
            range.end = semicolon < tokens.size() ? semicolon + 1 : cursor;
            break;
        }
        roots.push_back(range);
        index = range.end == 0 ? index : range.end - 1;
    }

    const std::set<std::string_view> reserved{
        "abs", "access", "after", "alias", "all", "and", "array", "assert",
        "attribute", "begin", "bit", "bit_vector", "boolean", "buffer", "bus",
        "character", "constant", "downto", "else", "elsif", "end", "entity",
        "exit", "file", "for", "function", "generate", "generic", "if", "impure",
        "in", "inertial", "inout", "integer", "is", "label", "library", "linkage",
        "literal", "loop", "map", "mod", "nand", "natural", "new", "next", "nor",
        "not", "null", "of", "on", "open", "or", "others", "out", "package",
        "port", "positive", "postponed", "procedure", "process", "protected", "pure",
        "range", "real", "record", "register", "reject", "rem", "report", "return",
        "rol", "ror", "select", "severity", "shared", "signal", "signed", "sla",
        "sll", "sra", "srl", "std_logic", "std_logic_vector", "string", "subtype",
        "then", "time", "to", "transport", "type", "unaffected", "unsigned", "use",
        "variable", "wait", "when", "while", "with", "xnor", "xor", "true", "false",
        "fs", "ps", "ns", "us", "ms", "sec", "min", "hr"
    };

    enum class ConstantState { Static, Dynamic, Unknown };
    for (const auto& architecture : roots) {
        if (architecture.requiresArchitectureBody &&
            architecture.bodyBegin == architecture.end) continue;
        std::set<std::string> runtimeNames;
        std::set<std::string> integerRuntimeNames;
        std::set<std::size_t> integerDeclarationLines;
        if (const auto ports = entityPorts.find(architecture.entity);
            ports != entityPorts.end()) runtimeNames.insert(ports->second.begin(), ports->second.end());
        std::set<std::string> staticSeeds{"true", "false"};
        if (const auto generics = entityGenerics.find(architecture.entity);
            generics != entityGenerics.end())
            staticSeeds.insert(generics->second.begin(), generics->second.end());

        // Signals and variables anywhere below the architecture root are runtime
        // objects. Enumeration literals are static atoms and can participate in
        // a constant value.
        for (auto token = architecture.declarationsBegin; token < architecture.end; ++token) {
            const auto word = lower(tokens[token].text);
            if (word == "signal" || word == "variable") {
                auto colon = token + 1;
                while (colon < architecture.end && tokens[colon].text != ":" &&
                       tokens[colon].text != ";") ++colon;
                if (colon < architecture.end && tokens[colon].text == ":") {
                    auto typeEnd = colon + 1;
                    while (typeEnd < architecture.end &&
                           tokens[typeEnd].text != ":=" && tokens[typeEnd].text != ";")
                        ++typeEnd;
                    const bool isInteger = colon + 1 < typeEnd &&
                        lower(tokens[colon + 1].text) == "integer";
                    for (auto name = token + 1; name < colon; ++name) {
                        if (tokens[name].kind == parser::HdlTokenKind::Identifier) {
                            runtimeNames.insert(lower(tokens[name].text));
                            if (isInteger)
                                integerRuntimeNames.insert(lower(tokens[name].text));
                        }
                    }
                    if (isInteger) integerDeclarationLines.insert(tokens[token].line);
                }
            }
            if (word == "type") {
                auto isToken = token + 1;
                while (isToken < architecture.end &&
                       lower(tokens[isToken].text) != "is" && tokens[isToken].text != ";")
                    ++isToken;
                if (isToken + 1 < architecture.end && tokens[isToken + 1].text == "(") {
                    const auto close = closeParen(tokens, isToken + 1);
                    if (close < architecture.end)
                        for (auto literal = isToken + 2; literal < close; ++literal)
                            if (tokens[literal].kind == parser::HdlTokenKind::Identifier)
                                staticSeeds.insert(lower(tokens[literal].text));
                }
            }
        }

        std::map<std::string, ConstantState> states;
        for (const auto& seed : staticSeeds) states.emplace(seed, ConstantState::Static);
        for (auto token = architecture.declarationsBegin; token < architecture.end; ++token) {
            if (lower(tokens[token].text) != "constant") continue;
            auto colon = token + 1;
            while (colon < architecture.end && tokens[colon].text != ":" &&
                   tokens[colon].text != ";") ++colon;
            if (colon >= architecture.end || tokens[colon].text != ":") continue;
            std::vector<std::pair<std::string, std::size_t>> names;
            for (auto name = token + 1; name < colon; ++name)
                if (tokens[name].kind == parser::HdlTokenKind::Identifier)
                    names.emplace_back(lower(tokens[name].text), name);
            auto end = colon + 1;
            int parentheses = 0;
            for (; end < architecture.end; ++end) {
                if (tokens[end].text == "(") ++parentheses;
                else if (tokens[end].text == ")" && parentheses > 0) --parentheses;
                else if (parentheses == 0 && tokens[end].text == ";") break;
            }
            if (end >= architecture.end) break;
            auto assignment = colon + 1;
            for (; assignment < end && tokens[assignment].text != ":="; ++assignment) {}
            if (assignment == end || assignment + 1 == end) {
                for (const auto& [name, location] : names) {
                    (void)location;
                    states[name] = ConstantState::Static;
                }
                token = end;
                continue;
            }

            const bool directBooleanType = colon + 1 < assignment &&
                lower(tokens[colon + 1].text) == "boolean";
            if (directBooleanType) {
                for (const auto& [name, location] : names) {
                    (void)location;
                    states[name] = ConstantState::Static;
                }
                token = end;
                continue;
            }

            auto isVhdlStaticAttrAt = [&](std::size_t pos) {
                if (pos + 2 >= end || tokens[pos + 1].text != "'") return false;
                const auto attr = lower(tokens[pos + 2].text);
                return attr == "range" || attr == "reverse_range" || attr == "length" ||
                       attr == "left" || attr == "right" || attr == "high" || attr == "low" ||
                       attr == "ascending" || attr == "subtype" || attr == "base" ||
                       attr == "pos" || attr == "val";
            };
            std::set<std::string> dependencies;
            for (auto rhs = assignment + 1; rhs < end; ++rhs) {
                if (tokens[rhs].kind != parser::HdlTokenKind::Identifier) continue;
                if (rhs > assignment + 1 && tokens[rhs - 1].text == ".") continue;
                if (isVhdlStaticAttrAt(rhs)) continue;
                const auto name = lower(tokens[rhs].text);
                if (!reserved.contains(name)) dependencies.insert(name);
            }
            ConstantState state = ConstantState::Static;
            std::string dynamicDependency;
            for (const auto& dependency : dependencies) {
                if (runtimeNames.contains(dependency)) {
                    state = ConstantState::Dynamic;
                    dynamicDependency = dependency;
                    break;
                }
                const auto known = states.find(dependency);
                if (known == states.end()) {
                    if (state != ConstantState::Dynamic) state = ConstantState::Unknown;
                    continue;
                }
                if (known->second == ConstantState::Dynamic) {
                    state = ConstantState::Dynamic;
                    dynamicDependency = dependency;
                    break;
                }
                if (known->second == ConstantState::Unknown)
                    state = ConstantState::Unknown;
            }
            for (const auto& [name, location] : names) {
                states[name] = state;
                if (state == ConstantState::Dynamic)
                    emit(result, "GJB9765.4.6.c", source,
                         tokens[location].line, tokens[location].column,
                         "常量 " + tokens[location].text +
                             " 的初值依赖运行期对象：" + dynamicDependency);
            }
            token = end;
        }

        // Native second branch: only <= assignments whose directly declared
        // signal/variable target carries the integer flag. Unknown names are not
        // promoted to rejected constants, so they stay under manual review.
        for (auto target = architecture.declarationsBegin;
             target + 2 < architecture.end; ++target) {
            if (tokens[target].kind != parser::HdlTokenKind::Identifier ||
                tokens[target + 1].text != "<=" ||
                !integerRuntimeNames.contains(lower(tokens[target].text)) ||
                integerDeclarationLines.contains(tokens[target].line)) continue;
            auto end = target + 2;
            int parentheses = 0;
            for (; end < architecture.end; ++end) {
                if (tokens[end].text == "(") ++parentheses;
                else if (tokens[end].text == ")" && parentheses > 0) --parentheses;
                else if (parentheses == 0 && tokens[end].text == ";") break;
            }
            if (end >= architecture.end) break;
            for (auto rhs = target + 2; rhs < end; ++rhs) {
                if (tokens[rhs].kind != parser::HdlTokenKind::Identifier) continue;
                const auto dependency = lower(tokens[rhs].text);
                const auto known = states.find(dependency);
                if (known == states.end() || known->second != ConstantState::Dynamic)
                    continue;
                emit(result, "GJB9765.4.6.c", source,
                     tokens[target].line, tokens[target].column,
                     "常量 " + tokens[target].text + " 的赋值表达式中 " +
                         tokens[rhs].text + " 不是固定整型值或可计算的固定整型值");
            }
            target = end;
        }
    }
}

void checkVhdlImplicitNumericConversions(
    AnalysisResult& result, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens) {
    enum class NumericKind { Integer, Real, Unsigned, Signed };
    struct ArchitectureRange {
        std::string entity;
        std::size_t begin{};
        std::size_t end{};
    };
    const auto numericKind = [&](std::size_t begin, std::size_t end)
        -> std::optional<NumericKind> {
        for (auto token = begin; token < end; ++token) {
            const auto word = lower(tokens[token].text);
            if (word == "integer") return NumericKind::Integer;
            if (word == "real") return NumericKind::Real;
            if (word == "unsigned") return NumericKind::Unsigned;
            if (word == "signed") return NumericKind::Signed;
        }
        return std::nullopt;
    };
    const auto mismatch = [](NumericKind left, NumericKind right) {
        if (left == right) return false;
        if ((left == NumericKind::Signed && right == NumericKind::Real) ||
            (left == NumericKind::Real && right == NumericKind::Signed)) return false;
        return true;
    };
    const auto kindName = [](NumericKind kind) -> std::string_view {
        switch (kind) {
        case NumericKind::Integer: return "整数";
        case NumericKind::Real: return "实数";
        case NumericKind::Unsigned: return "无符号数";
        case NumericKind::Signed: return "有符号数";
        }
        return "未知";
    };
    const auto collectDeclarations = [&](std::size_t begin, std::size_t end,
                                         std::map<std::string, NumericKind> declared) {
        for (auto token = begin; token < end; ++token) {
            const auto word = lower(tokens[token].text);
            if (word != "signal" && word != "variable" && word != "constant") continue;
            auto colon = token + 1;
            while (colon < end && tokens[colon].text != ":" &&
                   tokens[colon].text != ";") ++colon;
            if (colon >= end || tokens[colon].text != ":") continue;
            auto typeEnd = colon + 1;
            int depth = 0;
            for (; typeEnd < end; ++typeEnd) {
                if (tokens[typeEnd].text == "(") ++depth;
                else if (tokens[typeEnd].text == ")" && depth > 0) --depth;
                else if (depth == 0 && (tokens[typeEnd].text == ";" ||
                         tokens[typeEnd].text == ":=")) break;
            }
            if (const auto kind = numericKind(colon + 1, typeEnd))
                for (auto name = token + 1; name < colon; ++name)
                    if (tokens[name].kind == parser::HdlTokenKind::Identifier)
                        declared[lower(tokens[name].text)] = *kind;
        }
        return declared;
    };
    const auto scanImplicitAssignments = [&](std::size_t begin, std::size_t rangeEnd,
                                             const auto& declared) {
        std::set<std::tuple<std::size_t, std::string, std::string>> reported;
        const auto hasCompleteOuterCast = [&](std::size_t rhsBegin, std::size_t end) {
            if (rhsBegin + 1 >= end ||
                tokens[rhsBegin].kind != parser::HdlTokenKind::Identifier ||
                tokens[rhsBegin + 1].text != "(") return false;
            const auto cast = lower(tokens[rhsBegin].text);
            return (cast == "integer" || cast == "real" || cast == "unsigned" ||
                    cast == "signed") && closeParen(tokens, rhsBegin + 1) + 1 == end;
        };
        const auto inspectRhs = [&](std::size_t targetToken, std::string_view targetText,
                                    NumericKind targetKind, std::size_t rhsBegin,
                                    std::size_t end) {
            if (hasCompleteOuterCast(rhsBegin, end)) return;
            const auto target = lower(std::string(targetText));
            for (auto rhs = rhsBegin; rhs < end; ++rhs) {
                if (tokens[rhs].kind != parser::HdlTokenKind::Identifier) continue;
                if (rhs > rhsBegin && tokens[rhs - 1].text == ".") continue;
                if (rhs + 2 < end && tokens[rhs + 1].text == "'") {
                    const auto attr = lower(tokens[rhs + 2].text);
                    if (attr == "left" || attr == "right" || attr == "high" || attr == "low" ||
                        attr == "length" || attr == "pos" || attr == "range" || attr == "reverse_range" ||
                        attr == "ascending") {
                        // Static array/index attributes yield integer, not the base vector's type.
                        continue;
                    }
                }
                const auto sourceName = lower(tokens[rhs].text);
                const auto sourceType = declared.find(sourceName);
                if (sourceType == declared.end() ||
                    !mismatch(targetKind, sourceType->second) ||
                    !reported.emplace(tokens[targetToken].offset, target, sourceName).second)
                    continue;
                emit(result, "GJB9765.4.6.d", source,
                     tokens[targetToken].line, tokens[targetToken].column,
                     "赋值在" + std::string(kindName(targetKind)) + " " +
                         std::string(targetText) + " 与" +
                         std::string(kindName(sourceType->second)) + " " +
                         tokens[rhs].text + " 之间使用了隐式转换");
            }
        };

        // VHDL object initializers lower to AST_VARASGN(0xa2) as well. Analyze
        // each declared target against the shared RHS before statement scans.
        for (auto token = begin; token < rangeEnd; ++token) {
            const auto word = lower(tokens[token].text);
            if (word != "signal" && word != "variable" && word != "constant") continue;
            auto colon = token + 1;
            while (colon < rangeEnd && tokens[colon].text != ":" &&
                   tokens[colon].text != ";") ++colon;
            if (colon >= rangeEnd || tokens[colon].text != ":") continue;
            auto assignment = colon + 1;
            int depth = 0;
            for (; assignment < rangeEnd; ++assignment) {
                if (tokens[assignment].text == "(") ++depth;
                else if (tokens[assignment].text == ")" && depth > 0) --depth;
                else if (depth == 0 && (tokens[assignment].text == ":=" ||
                         tokens[assignment].text == ";")) break;
            }
            if (assignment >= rangeEnd || tokens[assignment].text != ":=") continue;
            auto end = assignment + 1;
            depth = 0;
            for (; end < rangeEnd; ++end) {
                if (tokens[end].text == "(") ++depth;
                else if (tokens[end].text == ")" && depth > 0) --depth;
                else if (depth == 0 && tokens[end].text == ";") break;
            }
            if (end >= rangeEnd) break;
            for (auto name = token + 1; name < colon; ++name) {
                if (tokens[name].kind != parser::HdlTokenKind::Identifier) continue;
                const auto targetType = declared.find(lower(tokens[name].text));
                if (targetType != declared.end())
                    inspectRhs(name, tokens[name].text, targetType->second,
                               assignment + 1, end);
            }
            token = end;
        }

        for (auto token = begin; token + 2 < rangeEnd; ++token) {
            if (tokens[token].kind != parser::HdlTokenKind::Identifier ||
                (tokens[token + 1].text != "<=" && tokens[token + 1].text != ":=")) continue;
            const auto target = lower(tokens[token].text);
            const auto targetType = declared.find(target);
            if (targetType == declared.end()) continue;
            if (tokens[token + 1].text == "<=" && token > begin) {
                const auto previous = lower(tokens[token - 1].text);
                if (tokens[token - 1].text != ";" && tokens[token - 1].text != ":" &&
                    previous != "begin" && previous != "then" && previous != "else" &&
                    previous != "loop") continue;
            }
            auto end = token + 2;
            int depth = 0;
            bool controlExpression = false;
            for (; end < rangeEnd; ++end) {
                if (tokens[end].text == "(") ++depth;
                else if (tokens[end].text == ")" && depth > 0) --depth;
                else if (depth == 0 && tokens[end].text == ";") break;
                else if (depth == 0 && (lower(tokens[end].text) == "then" ||
                         lower(tokens[end].text) == "loop" ||
                         lower(tokens[end].text) == "generate")) {
                    controlExpression = true;
                    break;
                }
            }
            if (end >= rangeEnd || controlExpression) continue;
            inspectRhs(token, tokens[token].text, targetType->second, token + 2, end);
            token = end;
        }
    };

    std::map<std::string, std::map<std::string, NumericKind>> portsByEntity;
    for (std::size_t entity = 0; entity + 2 < tokens.size(); ++entity) {
        if (lower(tokens[entity].text) != "entity" ||
            (entity > 0 && lower(tokens[entity - 1].text) == "end") ||
            tokens[entity + 1].kind != parser::HdlTokenKind::Identifier) continue;
        const auto entityName = lower(tokens[entity + 1].text);
        auto entityEnd = entity + 2;
        while (entityEnd + 1 < tokens.size() &&
               !(lower(tokens[entityEnd].text) == "end" &&
                 (lower(tokens[entityEnd + 1].text) == "entity" ||
                  lower(tokens[entityEnd + 1].text) == entityName ||
                  tokens[entityEnd + 1].text == ";"))) ++entityEnd;
        for (auto port = entity + 2; port + 1 < entityEnd; ++port) {
            if (lower(tokens[port].text) != "port" || tokens[port + 1].text != "(") continue;
            const auto close = closeParen(tokens, port + 1);
            if (close >= entityEnd) break;
            auto segment = port + 2;
            int depth = 0;
            for (auto cursor = segment; cursor <= close; ++cursor) {
                if (cursor < close && tokens[cursor].text == "(") { ++depth; continue; }
                if (cursor < close && tokens[cursor].text == ")" && depth > 0) {
                    --depth;
                    continue;
                }
                if (cursor != close && !(depth == 0 && tokens[cursor].text == ";")) continue;
                auto colon = segment;
                while (colon < cursor && tokens[colon].text != ":") ++colon;
                if (colon < cursor) {
                    if (const auto kind = numericKind(colon + 1, cursor))
                        for (auto name = segment; name < colon; ++name)
                            if (tokens[name].kind == parser::HdlTokenKind::Identifier)
                                portsByEntity[entityName][lower(tokens[name].text)] = *kind;
                }
                segment = cursor + 1;
            }
            port = close;
        }
        entity = entityEnd;
    }

    std::vector<ArchitectureRange> architectures;
    for (std::size_t index = 0; index + 3 < tokens.size(); ++index) {
        if (lower(tokens[index].text) != "architecture" ||
            (index > 0 && lower(tokens[index - 1].text) == "end") ||
            lower(tokens[index + 2].text) != "of") continue;
        ArchitectureRange range{lower(tokens[index + 3].text), index, tokens.size()};
        const auto architectureName = lower(tokens[index + 1].text);
        std::vector<std::string> subprogramNames;
        std::vector<std::string> localPackageNames;
        for (auto cursor = index + 4; cursor < tokens.size(); ++cursor) {
            const auto word = lower(tokens[cursor].text);
            if ((word == "function" || word == "procedure") &&
                lower(tokens[cursor - 1].text) != "end") {
                auto marker = cursor + 1;
                int parentheses = 0;
                for (; marker < tokens.size(); ++marker) {
                    if (tokens[marker].text == "(") ++parentheses;
                    else if (tokens[marker].text == ")" && parentheses > 0) --parentheses;
                    else if (parentheses == 0 &&
                             (lower(tokens[marker].text) == "is" ||
                              tokens[marker].text == ";")) break;
                }
                if (marker < tokens.size() && lower(tokens[marker].text) == "is" &&
                    cursor + 1 < tokens.size())
                    subprogramNames.push_back(lower(tokens[cursor + 1].text));
                continue;
            }
            if (word == "package" && lower(tokens[cursor - 1].text) != "end") {
                const auto localName = cursor + 1 < tokens.size() &&
                    lower(tokens[cursor + 1].text) == "body" ? cursor + 2 : cursor + 1;
                auto marker = localName + 1;
                while (marker < tokens.size() && lower(tokens[marker].text) != "is" &&
                       tokens[marker].text != ";") ++marker;
                if (localName < tokens.size() && marker + 1 < tokens.size() &&
                    lower(tokens[marker].text) == "is" &&
                    lower(tokens[marker + 1].text) != "new")
                    localPackageNames.push_back(lower(tokens[localName].text));
                continue;
            }
            if (word == "end" && cursor + 1 < tokens.size()) {
                const auto next = lower(tokens[cursor + 1].text);
                if (!subprogramNames.empty() &&
                    (next == "function" || next == "procedure" ||
                     next == subprogramNames.back() || tokens[cursor + 1].text == ";")) {
                    subprogramNames.pop_back();
                    continue;
                }
                if (!localPackageNames.empty() &&
                    (next == "package" || next == localPackageNames.back() ||
                     tokens[cursor + 1].text == ";")) {
                    localPackageNames.pop_back();
                    continue;
                }
                if (next == "architecture" || next == architectureName ||
                    tokens[cursor + 1].text == ";") {
                    auto semicolon = cursor + 1;
                    while (semicolon < tokens.size() && tokens[semicolon].text != ";")
                        ++semicolon;
                    range.end = semicolon < tokens.size() ? semicolon + 1 : cursor + 1;
                    break;
                }
                continue;
            }
            if (!subprogramNames.empty() || !localPackageNames.empty()) continue;

            // A well-formed architecture has an explicit end. These syntactic
            // design-unit starts are a recovery boundary for incomplete input,
            // and mirror the native per-input-root state reset without treating
            // direct entity instantiations or package instantiations as roots.
            const bool startsEntity = word == "entity" && cursor + 2 < tokens.size() &&
                tokens[cursor + 1].kind == parser::HdlTokenKind::Identifier &&
                lower(tokens[cursor + 2].text) == "is";
            const bool startsArchitecture = word == "architecture" &&
                cursor + 3 < tokens.size() && lower(tokens[cursor + 2].text) == "of";
            const auto packageName = cursor + 1 < tokens.size() &&
                lower(tokens[cursor + 1].text) == "body" ? cursor + 2 : cursor + 1;
            const bool startsPackage = word == "package" && packageName < tokens.size() &&
                tokens[packageName].kind == parser::HdlTokenKind::Identifier &&
                packageName + 1 < tokens.size() &&
                lower(tokens[packageName + 1].text) == "is" &&
                (packageName + 2 >= tokens.size() ||
                 lower(tokens[packageName + 2].text) != "new");
            const bool startsConfiguration = word == "configuration" &&
                cursor + 4 < tokens.size() && lower(tokens[cursor + 2].text) == "of";
            if (startsEntity || startsArchitecture || startsPackage || startsConfiguration) {
                range.end = cursor;
                break;
            }
        }
        architectures.push_back(range);
        index = range.end == 0 ? index : range.end - 1;
    }

    for (const auto& architecture : architectures) {
        std::map<std::string, NumericKind> declared;
        if (const auto ports = portsByEntity.find(architecture.entity);
            ports != portsByEntity.end()) declared = ports->second;
        declared = collectDeclarations(architecture.begin, architecture.end,
                                       std::move(declared));
        scanImplicitAssignments(architecture.begin, architecture.end, declared);
    }

    const auto scanMixedSignedness = [&](std::size_t rootBegin, std::size_t rootEnd,
                                         const auto& declared) {
        struct ExpressionRange { std::size_t begin; std::size_t end; };
        std::set<std::pair<std::size_t, std::size_t>> expressionKeys;
        std::vector<ExpressionRange> expressions;
        const auto addExpression = [&](std::size_t begin, std::size_t end) {
            if (begin >= end || begin >= rootEnd) return;
            end = std::min(end, rootEnd);
            if (expressionKeys.emplace(begin, end).second)
                expressions.push_back({begin, end});
        };
        const auto expressionEnd = [&](std::size_t begin,
                                       const std::set<std::string>& boundaries) {
            int depth = 0;
            for (auto cursor = begin; cursor < rootEnd; ++cursor) {
                if (tokens[cursor].text == "(") ++depth;
                else if (tokens[cursor].text == ")" && depth > 0) --depth;
                else if (depth == 0 && boundaries.contains(lower(tokens[cursor].text)))
                    return cursor;
            }
            return rootEnd;
        };
        for (auto token = rootBegin; token < rootEnd; ++token) {
            const auto word = lower(tokens[token].text);
            if (tokens[token].text == ":=") {
                addExpression(token + 1, expressionEnd(token + 1, {";"}));
                continue;
            }
            if (tokens[token].text == "<=" && token > rootBegin &&
                tokens[token - 1].kind == parser::HdlTokenKind::Identifier) {
                const auto previous = token >= rootBegin + 2
                    ? lower(tokens[token - 2].text) : std::string{};
                if (token == rootBegin + 1 || tokens[token - 2].text == ";" ||
                    tokens[token - 2].text == ":" || previous == "begin" ||
                    previous == "then" || previous == "else" || previous == "loop")
                    addExpression(token + 1, expressionEnd(token + 1, {";"}));
                continue;
            }
            if ((word == "if" || word == "elsif") &&
                !(token > rootBegin && lower(tokens[token - 1].text) == "end")) {
                addExpression(token + 1, expressionEnd(token + 1, {"then"}));
            } else if (word == "while") {
                addExpression(token + 1, expressionEnd(token + 1, {"loop"}));
            } else if (word == "assert") {
                addExpression(token + 1,
                              expressionEnd(token + 1, {"report", "severity", ";"}));
            } else if (word == "return") {
                addExpression(token + 1, expressionEnd(token + 1, {";"}));
            } else if (word == "case") {
                addExpression(token + 1, expressionEnd(token + 1, {"is"}));
            }
        }

        struct OperatorInfo { int precedence; bool reports; };
        const auto operatorInfo = [](std::string_view text)
            -> std::optional<OperatorInfo> {
            if (text == "or" || text == "nor" || text == "xor" || text == "xnor" ||
                text == "and" || text == "nand") return OperatorInfo{1, true};
            if (text == "=" || text == "/=" || text == "<" || text == "<=" ||
                text == ">" || text == ">=") return OperatorInfo{2, true};
            if (text == "sll" || text == "srl" || text == "sla" || text == "sra" ||
                text == "rol" || text == "ror") return OperatorInfo{3, false};
            if (text == "&") return OperatorInfo{4, false};
            if (text == "+" || text == "-") return OperatorInfo{4, true};
            if (text == "*" || text == "/") return OperatorInfo{5, true};
            if (text == "mod" || text == "rem") return OperatorInfo{5, false};
            if (text == "**") return OperatorInfo{6, false};
            return std::nullopt;
        };
        const auto canEndOperand = [&](std::size_t token) {
            if (tokens[token].kind == parser::HdlTokenKind::Identifier ||
                tokens[token].kind == parser::HdlTokenKind::Number ||
                tokens[token].kind == parser::HdlTokenKind::String ||
                tokens[token].text == ")") return true;
            const auto text = lower(tokens[token].text);
            return text == "'0'" || text == "'1'" || text == "true" || text == "false";
        };
        std::set<std::size_t> reportedOperators;
        const auto scanExpression = [&](auto&& self, std::size_t begin,
                                        std::size_t end) -> void {
            while (begin < end && tokens[begin].text == "(" &&
                   closeParen(tokens, begin) + 1 == end) {
                ++begin;
                --end;
            }
            if (begin >= end) return;

            int depth = 0;
            std::size_t segment = begin;
            bool split = false;
            for (auto cursor = begin; cursor < end; ++cursor) {
                if (tokens[cursor].text == "(") ++depth;
                else if (tokens[cursor].text == ")" && depth > 0) --depth;
                else if (depth == 0 && (lower(tokens[cursor].text) == "when" ||
                         lower(tokens[cursor].text) == "else" ||
                         tokens[cursor].text == "," || tokens[cursor].text == "=>")) {
                    self(self, segment, cursor);
                    segment = cursor + 1;
                    split = true;
                }
            }
            if (split) {
                self(self, segment, end);
                return;
            }

            std::optional<std::size_t> root;
            int rootPrecedence = std::numeric_limits<int>::max();
            depth = 0;
            for (auto cursor = begin; cursor < end; ++cursor) {
                if (tokens[cursor].text == "(") { ++depth; continue; }
                if (tokens[cursor].text == ")") { if (depth > 0) --depth; continue; }
                if (depth != 0) continue;
                const auto info = operatorInfo(lower(tokens[cursor].text));
                if (!info || cursor == begin || cursor + 1 >= end ||
                    !canEndOperand(cursor - 1)) continue;
                if (info->precedence <= rootPrecedence) {
                    root = cursor; // rightmost at equal precedence: left associative.
                    rootPrecedence = info->precedence;
                }
            }
            if (root) {
                const auto info = *operatorInfo(lower(tokens[*root].text));
                // Evaluate effective VHDL numeric kinds AFTER explicit type conversions
                // (signed(...), unsigned(...), to_signed(...), to_unsigned(...)),
                // never leaking raw inner identifier types past an explicit cast,
                // while preserving mixed subtrees so nested mixed nodes (e.g. `(s + u) * (s and u)`)
                // are also reported.
                struct KindMask {
                    bool hasSigned{false};
                    bool hasUnsigned{false};
                    std::string signedName;
                    std::string unsignedName;
                };
                auto effectiveKinds = [&](auto&& effSelf, std::size_t eBegin,
                                          std::size_t eEnd) -> KindMask {
                    while (eBegin < eEnd && tokens[eBegin].text == "(" &&
                           closeParen(tokens, eBegin) + 1 == eEnd) {
                        ++eBegin;
                        --eEnd;
                    }
                    if (eBegin >= eEnd) return {};
                    if (eBegin + 1 < eEnd &&
                        (tokens[eBegin].text == "+" || tokens[eBegin].text == "-" ||
                         lower(tokens[eBegin].text) == "abs" || lower(tokens[eBegin].text) == "not")) {
                        return effSelf(effSelf, eBegin + 1, eEnd);
                    }
                    if (tokens[eBegin].kind == parser::HdlTokenKind::Identifier &&
                        eBegin + 1 < eEnd && tokens[eBegin + 1].text == "(" &&
                        closeParen(tokens, eBegin + 1) + 1 == eEnd) {
                        const auto fn = lower(tokens[eBegin].text);
                        if (fn == "signed" || fn == "to_signed") {
                            return {true, false, tokens[eBegin].text, {}};
                        }
                        if (fn == "unsigned" || fn == "to_unsigned") {
                            return {false, true, {}, tokens[eBegin].text};
                        }
                        if (fn == "resize" || fn == "shift_left" || fn == "shift_right" ||
                            fn == "rotate_left" || fn == "rotate_right") {
                            const auto close = closeParen(tokens, eBegin + 1);
                            int d = 0;
                            std::size_t comma = close;
                            for (auto k = eBegin + 2; k < close; ++k) {
                                if (tokens[k].text == "(") ++d;
                                else if (tokens[k].text == ")") --d;
                                else if (d == 0 && tokens[k].text == ",") { comma = k; break; }
                            }
                            return effSelf(effSelf, eBegin + 2, comma);
                        }
                        if (const auto found = declared.find(fn); found != declared.end()) {
                            if (found->second == NumericKind::Signed)
                                return {true, false, tokens[eBegin].text, {}};
                            return {false, true, {}, tokens[eBegin].text};
                        }
                        return {};
                    }
                    if (tokens[eBegin].kind == parser::HdlTokenKind::Identifier &&
                        eBegin + 2 < eEnd && tokens[eBegin + 1].text == "'" &&
                        tokens[eBegin + 2].text == "(" &&
                        closeParen(tokens, eBegin + 2) + 1 == eEnd) {
                        const auto q = lower(tokens[eBegin].text);
                        if (q == "signed") return {true, false, tokens[eBegin].text, {}};
                        if (q == "unsigned") return {false, true, {}, tokens[eBegin].text};
                        return {};
                    }
                    if (eBegin + 1 == eEnd && tokens[eBegin].kind == parser::HdlTokenKind::Identifier) {
                        if (const auto found = declared.find(lower(tokens[eBegin].text));
                            found != declared.end()) {
                            if (found->second == NumericKind::Signed)
                                return {true, false, tokens[eBegin].text, {}};
                            return {false, true, {}, tokens[eBegin].text};
                        }
                        return {};
                    }
                    std::optional<std::size_t> subRoot;
                    int subPrec = std::numeric_limits<int>::max();
                    int d = 0;
                    for (auto k = eBegin; k < eEnd; ++k) {
                        if (tokens[k].text == "(") { ++d; continue; }
                        if (tokens[k].text == ")") { if (d > 0) --d; continue; }
                        if (d != 0) continue;
                        const auto op = operatorInfo(lower(tokens[k].text));
                        if (!op || k == eBegin || k + 1 >= eEnd || !canEndOperand(k - 1)) continue;
                        if (op->precedence <= subPrec) {
                            subRoot = k;
                            subPrec = op->precedence;
                        }
                    }
                    if (subRoot) {
                        const auto lk = effSelf(effSelf, eBegin, *subRoot);
                        const auto rk = effSelf(effSelf, *subRoot + 1, eEnd);
                        KindMask combined;
                        combined.hasSigned = lk.hasSigned || rk.hasSigned;
                        combined.hasUnsigned = lk.hasUnsigned || rk.hasUnsigned;
                        combined.signedName = lk.hasSigned ? lk.signedName : rk.signedName;
                        combined.unsignedName = lk.hasUnsigned ? lk.unsignedName : rk.unsignedName;
                        return combined;
                    }
                    return {};
                };
                if (info.reports && reportedOperators.insert(tokens[*root].offset).second) {
                    const auto leftKind = effectiveKinds(effectiveKinds, begin, *root);
                    const auto rightKind = effectiveKinds(effectiveKinds, *root + 1, end);
                    const bool mixed = (leftKind.hasSigned && rightKind.hasUnsigned) ||
                                       (leftKind.hasUnsigned && rightKind.hasSigned);
                    if (mixed) {
                        const std::string sName = leftKind.hasSigned
                            ? leftKind.signedName : rightKind.signedName;
                        const std::string uName = leftKind.hasUnsigned
                            ? leftKind.unsignedName : rightKind.unsignedName;
                        emit(result, "GJB9765.4.6.e", source,
                             tokens[*root].line, tokens[*root].column,
                             "同一运算式混用了有符号数 " + (sName.empty() ? std::string("expr") : sName) +
                                 " 和无符号数 " + (uName.empty() ? std::string("expr") : uName));
                    }
                }
                self(self, begin, *root);
                self(self, *root + 1, end);
                return;
            }

            // No top-level binary operator: inspect function/index arguments
            // and nested parenthesized expressions without combining siblings.
            for (auto cursor = begin; cursor < end; ++cursor) {
                if (tokens[cursor].text != "(") continue;
                const auto close = closeParen(tokens, cursor);
                if (close >= end) break;
                self(self, cursor + 1, close);
                cursor = close;
            }
        };
        for (const auto& expression : expressions)
            scanExpression(scanExpression, expression.begin, expression.end);
    };

    for (const auto& architecture : architectures) {
        std::map<std::string, NumericKind> declared;
        if (const auto ports = portsByEntity.find(architecture.entity);
            ports != portsByEntity.end()) declared = ports->second;
        declared = collectDeclarations(architecture.begin, architecture.end,
                                       std::move(declared));
        scanMixedSignedness(architecture.begin, architecture.end, declared);
    }

    // Both recovered native entries have no architecture gate. Cover
    // independent package specifications and bodies as separate roots for
    // 4.6.d and 4.6.e, resetting declaration maps at every root.
    struct PackageRange { std::size_t begin{}; std::size_t end{}; };
    std::vector<PackageRange> packages;
    for (std::size_t index = 0; index + 2 < tokens.size(); ++index) {
        if (lower(tokens[index].text) != "package" ||
            (index > 0 && lower(tokens[index - 1].text) == "end") ||
            std::ranges::any_of(architectures, [index](const auto& architecture) {
                return architecture.begin < index && index < architecture.end;
            })) continue;
        const bool isBody = lower(tokens[index + 1].text) == "body";
        const auto nameToken = index + (isBody ? 2U : 1U);
        if (nameToken >= tokens.size() ||
            tokens[nameToken].kind != parser::HdlTokenKind::Identifier) continue;
        auto isToken = nameToken + 1;
        while (isToken < tokens.size() && lower(tokens[isToken].text) != "is" &&
               tokens[isToken].text != ";") ++isToken;
        if (isToken >= tokens.size() || lower(tokens[isToken].text) != "is" ||
            (isToken + 1 < tokens.size() && lower(tokens[isToken + 1].text) == "new"))
            continue;

        PackageRange range{index, tokens.size()};
        const auto packageName = lower(tokens[nameToken].text);
        std::vector<std::string> subprogramNames;
        std::vector<std::string> localPackageNames;
        for (auto cursor = isToken + 1; cursor < tokens.size(); ++cursor) {
            const auto word = lower(tokens[cursor].text);
            if ((word == "function" || word == "procedure") &&
                (cursor == 0 || lower(tokens[cursor - 1].text) != "end")) {
                auto marker = cursor + 1;
                int parentheses = 0;
                for (; marker < tokens.size(); ++marker) {
                    if (tokens[marker].text == "(") ++parentheses;
                    else if (tokens[marker].text == ")" && parentheses > 0) --parentheses;
                    else if (parentheses == 0 &&
                             (lower(tokens[marker].text) == "is" ||
                              tokens[marker].text == ";")) break;
                }
                if (marker < tokens.size() && lower(tokens[marker].text) == "is")
                    subprogramNames.push_back(lower(tokens[cursor + 1].text));
                continue;
            }
            if (word == "package" &&
                (cursor == 0 || lower(tokens[cursor - 1].text) != "end")) {
                const auto localName = cursor + 1 < tokens.size() &&
                    lower(tokens[cursor + 1].text) == "body" ? cursor + 2 : cursor + 1;
                auto marker = localName + 1;
                while (marker < tokens.size() && lower(tokens[marker].text) != "is" &&
                       tokens[marker].text != ";") ++marker;
                if (marker + 1 < tokens.size() && lower(tokens[marker].text) == "is" &&
                    lower(tokens[marker + 1].text) != "new")
                    localPackageNames.push_back(lower(tokens[localName].text));
                continue;
            }
            if (word != "end" || cursor + 1 >= tokens.size()) continue;
            const auto next = lower(tokens[cursor + 1].text);
            if (!subprogramNames.empty() &&
                (next == "function" || next == "procedure" ||
                 next == subprogramNames.back() || tokens[cursor + 1].text == ";")) {
                subprogramNames.pop_back();
                continue;
            }
            if (!localPackageNames.empty() &&
                (next == "package" || next == localPackageNames.back() ||
                 tokens[cursor + 1].text == ";")) {
                localPackageNames.pop_back();
                continue;
            }
            if (next != "package" && next != packageName &&
                tokens[cursor + 1].text != ";") continue;
            auto semicolon = cursor + 2;
            while (semicolon < tokens.size() && tokens[semicolon].text != ";") ++semicolon;
            if (tokens[cursor + 1].text == ";") semicolon = cursor + 1;
            range.end = semicolon < tokens.size() ? semicolon + 1 : cursor;
            break;
        }
        packages.push_back(range);
        index = range.end == 0 ? index : range.end - 1;
    }
    for (const auto& package : packages) {
        const auto declared = collectDeclarations(package.begin, package.end, {});
        scanImplicitAssignments(package.begin, package.end, declared);
        scanMixedSignedness(package.begin, package.end, declared);
    }
}

void checkVhdlConstantControlConditions(
    AnalysisResult& result, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens) {
    const auto architectureAt = vhdlArchitectureOrdinals(tokens);
    std::map<std::size_t, std::vector<std::pair<std::size_t, std::string>>>
        constantsByArchitecture;
    for (std::size_t token = 0; token < tokens.size(); ++token) {
        if (lower(tokens[token].text) != "constant") continue;
        auto colon = token + 1;
        auto end = token + 1;
        for (; end < tokens.size() && tokens[end].text != ";"; ++end)
            if (tokens[end].text == ":" && colon == token + 1) colon = end;
        if (colon == token + 1 || end == tokens.size()) continue;
        const bool initialized = std::ranges::any_of(
            tokens.begin() + static_cast<std::ptrdiff_t>(colon + 1),
            tokens.begin() + static_cast<std::ptrdiff_t>(end),
            [](const auto& item) { return item.text == ":="; });
        if (!initialized) continue; // A deferred constant has no local value.
        for (auto name = token + 1; name < colon; ++name)
            if (tokens[name].kind == parser::HdlTokenKind::Identifier)
                constantsByArchitecture[architectureAt[token]].push_back(
                    {token, lower(tokens[name].text)});
        token = end;
    }

    // VHDL generics are elaboration-time constants and occupy the same native
    // resolved-name side of this predicate.  Bind entity GENERIC clauses to
    // the matching ARCHITECTURE ... OF entity instead of borrowing component
    // generics or names from a different design unit.
    std::map<std::string, std::set<std::string>> genericsByEntity;
    for (std::size_t entity = 0; entity + 2 < tokens.size(); ++entity) {
        if (lower(tokens[entity].text) != "entity" ||
            (entity > 0 && lower(tokens[entity - 1].text) == "end") ||
            tokens[entity + 1].kind != parser::HdlTokenKind::Identifier ||
            lower(tokens[entity + 2].text) != "is") continue;
        const auto entityName = lower(tokens[entity + 1].text);
        auto endEntity = entity + 3;
        for (; endEntity < tokens.size(); ++endEntity) {
            if (lower(tokens[endEntity].text) == "architecture") break;
            if (lower(tokens[endEntity].text) == "end" && endEntity + 1 < tokens.size() &&
                (tokens[endEntity + 1].text == ";" ||
                 lower(tokens[endEntity + 1].text) == "entity" ||
                 lower(tokens[endEntity + 1].text) == entityName)) break;
        }
        for (auto token = entity + 3; token + 1 < endEntity; ++token) {
            if (lower(tokens[token].text) != "generic" || tokens[token + 1].text != "(")
                continue;
            const auto close = closeParen(tokens, token + 1);
            if (close >= endEntity) break;
            auto segment = token + 2;
            for (auto cursor = segment; cursor <= close; ++cursor) {
                if (cursor != close && tokens[cursor].text != ";") continue;
                auto colon = segment;
                while (colon < cursor && tokens[colon].text != ":") ++colon;
                if (colon < cursor)
                    for (auto name = segment; name < colon; ++name)
                        if (tokens[name].kind == parser::HdlTokenKind::Identifier)
                            genericsByEntity[entityName].insert(lower(tokens[name].text));
                segment = cursor + 1;
            }
            token = close;
        }
        entity = endEntity;
    }
    std::map<std::size_t, std::string> architectureEntity;
    for (std::size_t token = 0; token + 1 < tokens.size(); ++token) {
        if (lower(tokens[token].text) != "architecture" ||
            (token > 0 && lower(tokens[token - 1].text) == "end")) continue;
        for (auto cursor = token + 1; cursor + 1 < tokens.size() &&
             lower(tokens[cursor].text) != "is"; ++cursor) {
            if (lower(tokens[cursor].text) == "of" &&
                tokens[cursor + 1].kind == parser::HdlTokenKind::Identifier) {
                architectureEntity[architectureAt[token]] = lower(tokens[cursor + 1].text);
                break;
            }
        }
    }
    const auto staticNamesAt = [&](std::size_t token) {
        std::set<std::string> staticNames{"true", "false"};
        const auto architecture = architectureAt[token];
        if (const auto declarations = constantsByArchitecture.find(architecture);
            declarations != constantsByArchitecture.end())
            for (const auto& [position, name] : declarations->second)
                if (position < token) staticNames.insert(name);
        if (const auto entity = architectureEntity.find(architecture);
            entity != architectureEntity.end())
            if (const auto generics = genericsByEntity.find(entity->second);
                generics != genericsByEntity.end())
                staticNames.insert(generics->second.begin(), generics->second.end());
        return staticNames;
    };

    const auto strip = [&](std::size_t& begin, std::size_t& end) {
        while (begin < end && tokens[begin].text == "(" &&
               closeParen(tokens, begin) + 1 == end) {
            ++begin;
            --end;
        }
    };
    const auto staticAtom = [&](std::size_t begin, std::size_t end,
                                const std::set<std::string>& staticNames) {
        strip(begin, end);
        if (begin + 1 != end) return false;
        const auto& item = tokens[begin];
        if (item.kind == parser::HdlTokenKind::Number ||
            item.kind == parser::HdlTokenKind::String) return true;
        return item.kind == parser::HdlTokenKind::Identifier &&
               staticNames.contains(lower(item.text));
    };
    const auto staticCondition = [&](std::size_t begin, std::size_t end,
                                     const std::set<std::string>& staticNames) {
        strip(begin, end);
        if (staticAtom(begin, end, staticNames)) return true;
        int depth = 0;
        std::size_t relation = end;
        for (auto cursor = begin; cursor < end; ++cursor) {
            if (tokens[cursor].text == "(") { ++depth; continue; }
            if (tokens[cursor].text == ")") { --depth; continue; }
            if (depth == 0 && (tokens[cursor].text == "=" ||
                tokens[cursor].text == "/=" || tokens[cursor].text == "<" ||
                tokens[cursor].text == "<=" || tokens[cursor].text == ">" ||
                tokens[cursor].text == ">=")) {
                if (relation != end) return false;
                relation = cursor;
            }
        }
        return relation != end && staticAtom(begin, relation, staticNames) &&
               staticAtom(relation + 1, end, staticNames);
    };

    for (std::size_t token = 0; token < tokens.size(); ++token) {
        if (lower(tokens[token].text) != "while" ||
            (token > 0 && lower(tokens[token - 1].text) == "end")) continue;
        auto loop = token + 1;
        int parentheses = 0;
        for (; loop < tokens.size(); ++loop) {
            if (tokens[loop].text == "(") ++parentheses;
            else if (tokens[loop].text == ")" && parentheses > 0) --parentheses;
            else if (parentheses == 0 && lower(tokens[loop].text) == "loop") break;
            else if (parentheses == 0 && tokens[loop].text == ";") break;
        }
        if (loop == tokens.size() || lower(tokens[loop].text) != "loop") continue;
        const auto staticNames = staticNamesAt(token);
        if (!staticCondition(token + 1, loop, staticNames)) continue;
        emit(result, "GJB9765.4.7.c", source,
             tokens[token].line, tokens[token].column,
             "WHILE 条件使用了常量表达式");
    }

    for (std::size_t token = 0; token < tokens.size(); ++token) {
        const auto word = lower(tokens[token].text);
        if ((word == "if" || word == "elsif") &&
            !(word == "if" && token > 0 && lower(tokens[token - 1].text) == "end")) {
            auto thenToken = token + 1;
            int parentheses = 0;
            for (; thenToken < tokens.size(); ++thenToken) {
                if (tokens[thenToken].text == "(") ++parentheses;
                else if (tokens[thenToken].text == ")" && parentheses > 0) --parentheses;
                else if (parentheses == 0 && lower(tokens[thenToken].text) == "then") break;
                else if (parentheses == 0 && tokens[thenToken].text == ";") break;
            }
            if (thenToken < tokens.size() && lower(tokens[thenToken].text) == "then" &&
                staticCondition(token + 1, thenToken, staticNamesAt(token)))
                emit(result, "GJB9765.4.7.a", source,
                     tokens[token].line, tokens[token].column,
                     "禁止常量条件表达式");
            continue;
        }
        if (word == "case" &&
            !(token > 0 && lower(tokens[token - 1].text) == "end")) {
            auto isToken = token + 1;
            int parentheses = 0;
            for (; isToken < tokens.size(); ++isToken) {
                if (tokens[isToken].text == "(") ++parentheses;
                else if (tokens[isToken].text == ")" && parentheses > 0) --parentheses;
                else if (parentheses == 0 && lower(tokens[isToken].text) == "is") break;
                else if (parentheses == 0 &&
                         (lower(tokens[isToken].text) == "generate" ||
                          tokens[isToken].text == ";")) break;
            }
            if (isToken < tokens.size() && lower(tokens[isToken].text) == "is" &&
                staticCondition(token + 1, isToken, staticNamesAt(token)))
                emit(result, "GJB9765.4.7.a", source,
                     tokens[token].line, tokens[token].column,
                     "禁止常量条件表达式");
        }
    }

    for (std::size_t token = 0; token + 3 < tokens.size(); ++token) {
        if (lower(tokens[token].text) != "for" ||
            tokens[token + 1].kind != parser::HdlTokenKind::Identifier ||
            lower(tokens[token + 2].text) != "in") continue;
        auto direction = tokens.size();
        auto terminator = token + 3;
        int parentheses = 0;
        for (; terminator < tokens.size(); ++terminator) {
            if (tokens[terminator].text == "(") ++parentheses;
            else if (tokens[terminator].text == ")" && parentheses > 0) --parentheses;
            else if (parentheses == 0 &&
                     (lower(tokens[terminator].text) == "to" ||
                      lower(tokens[terminator].text) == "downto")) direction = terminator;
            else if (parentheses == 0 &&
                     (lower(tokens[terminator].text) == "loop" ||
                      lower(tokens[terminator].text) == "generate" ||
                      tokens[terminator].text == ";")) break;
        }
        if (direction == tokens.size() || terminator == tokens.size() ||
            (lower(tokens[terminator].text) != "loop" &&
             lower(tokens[terminator].text) != "generate")) continue;
        const auto staticNames = staticNamesAt(token);
        const auto checkBound = [&](std::size_t begin, std::size_t end) {
            strip(begin, end);
            if (begin + 1 != end ||
                tokens[begin].kind != parser::HdlTokenKind::Identifier ||
                staticNames.contains(lower(tokens[begin].text))) return;
            emit(result, "GJB9765.4.7.a", source,
                 tokens[begin].line, tokens[begin].column,
                 "禁止非常量的循环条件：" + tokens[begin].text);
        };
        checkBound(token + 3, direction);
        checkBound(direction + 1, terminator);
        token = terminator;
    }
}

struct VhdlNativeClockRelations {
    std::set<std::string> names;
    std::set<std::size_t> sourceLines;
};

std::vector<bool> vhdlDirectArchitectureTokenMask(
    const std::vector<parser::HdlToken>& tokens,
    std::size_t architecture, std::size_t limit) {
    std::vector<bool> direct(tokens.size(), false);
    std::vector<std::string> nestedScopes;
    bool architectureStatements = false;
    const std::set<std::string_view> nestedScopeWords{
        "process", "function", "procedure", "block", "generate"
    };
    for (auto cursor = architecture; cursor < limit; ++cursor) {
        const auto word = lower(tokens[cursor].text);
        if (word == "end") {
            const auto next = cursor + 1 < limit
                ? lower(tokens[cursor + 1].text) : std::string{};
            if (nestedScopeWords.contains(next)) {
                const auto scope = std::find(
                    nestedScopes.rbegin(), nestedScopes.rend(), next);
                if (scope != nestedScopes.rend())
                    nestedScopes.erase(std::next(scope).base());
            } else if (!nestedScopes.empty() &&
                       (nestedScopes.back() == "function" ||
                        nestedScopes.back() == "procedure") &&
                       (next == ";" ||
                        (cursor + 2 < limit &&
                         tokens[cursor + 1].kind == parser::HdlTokenKind::Identifier &&
                         tokens[cursor + 2].text == ";"))) {
                nestedScopes.pop_back();
            }
            continue;
        }
        if (word == "begin" && nestedScopes.empty()) {
            architectureStatements = true;
            continue;
        }
        direct[cursor] = architectureStatements && nestedScopes.empty();
        if (!nestedScopeWords.contains(word) ||
            (cursor > architecture && lower(tokens[cursor - 1].text) == "end"))
            continue;
        if (word == "function" || word == "procedure") {
            int parentheses = 0;
            bool hasBody = false;
            for (auto lookahead = cursor + 1; lookahead < limit; ++lookahead) {
                if (tokens[lookahead].text == "(") ++parentheses;
                else if (tokens[lookahead].text == ")" && parentheses > 0) --parentheses;
                else if (parentheses == 0 && lower(tokens[lookahead].text) == "is") {
                    hasBody = true;
                    break;
                } else if (parentheses == 0 && tokens[lookahead].text == ";") {
                    break;
                }
            }
            if (!hasBody) continue;
        }
        nestedScopes.push_back(word);
    }
    return direct;
}

VhdlNativeClockRelations vhdlNativeClockRelations12(
    const std::vector<parser::HdlToken>& tokens,
    std::size_t architecture, std::size_t limit,
    const parser::DesignUnitInfo& unit,
    const core::SourceFile& source,
    const std::set<std::string>& parsedClocks);

void checkVhdlGatedClocks(AnalysisResult& result, const core::SourceFile& source,
                          const std::vector<parser::HdlToken>& tokens) {
    struct Assignment {
        std::string target;
        std::vector<std::string> dependencies;
        std::vector<std::string> reconvergenceIdentifiers;
        std::size_t targetToken{};
        bool gated{};
        bool gatingRelation{};
        bool combinational{};
        bool inverted{};
        bool reconvergenceRoot{};
    };
    struct ArchitectureRange {
        std::string entity;
        std::size_t begin{};
        std::size_t end{};
    };

    std::vector<ArchitectureRange> ranges;
    for (std::size_t index = 0; index + 3 < tokens.size(); ++index) {
        if (lower(tokens[index].text) != "architecture" ||
            lower(tokens[index + 2].text) != "of") continue;
        ranges.push_back({lower(tokens[index + 3].text), index, tokens.size()});
    }
    for (std::size_t index = 0; index + 1 < ranges.size(); ++index)
        ranges[index].end = ranges[index + 1].begin;

    const std::set<std::string_view> gatingOperators{"and", "or"};
    const std::set<std::string_view> combinationalOperators{
        "not", "and", "or", "xor", "nand", "nor", "xnor", "when",
        "sll", "srl", "sla", "sra", "rol", "ror", "+", "-", "*", "/"
    };
    const std::set<std::string_view> reconvergenceOperators{
        "not", "and", "or", "xor", "nand", "nor", "xnor", "when"
    };
    for (const auto& unit : result.structure) {
        if (unit.kind != parser::DesignUnitKind::VhdlEntity ||
            unit.location.file.lexically_normal() != source.path().lexically_normal()) continue;
        std::set<std::string> clocks;
        for (const auto& clock : unit.clocks) {
            if (clock.location.file.lexically_normal() == source.path().lexically_normal())
                clocks.insert(lower(clock.signal));
        }
        if (clocks.empty()) continue;

        for (const auto& range : ranges) {
            if (range.entity != lower(unit.name)) continue;
            const auto reconvergenceClocks = vhdlNativeClockRelations12(
                tokens, range.begin, range.end, unit, source, clocks).names;
            const auto directArchitectureStatement = vhdlDirectArchitectureTokenMask(
                tokens, range.begin, range.end);

            std::map<std::string, std::vector<Assignment>> assignments;
            std::map<std::string, std::size_t> nativeGateCandidates;
            std::map<std::string, std::size_t> nativeGateRelations;
            for (std::size_t index = range.begin; index + 2 < range.end; ++index) {
                if (tokens[index].kind != parser::HdlTokenKind::Identifier ||
                    tokens[index + 1].text != "<=") continue;
                if (index > range.begin) {
                    const auto previous = lower(tokens[index - 1].text);
                    if (tokens[index - 1].text != ";" && tokens[index - 1].text != ":" &&
                        previous != "begin" && previous != "then" && previous != "else" &&
                        previous != "loop" && previous != "select") continue;
                }
                auto end = index + 2;
                int parentheses = 0;
                for (; end < range.end; ++end) {
                    if (tokens[end].text == "(") ++parentheses;
                    else if (tokens[end].text == ")") --parentheses;
                    else if (parentheses == 0 && tokens[end].text == ";") break;
                }
                if (end == range.end) continue;
                Assignment assignment;
                assignment.target = lower(tokens[index].text);
                assignment.targetToken = index;
                std::vector<std::size_t> rhsWithoutParentheses;
                for (auto rhs = index + 2; rhs < end; ++rhs) {
                    const auto word = lower(tokens[rhs].text);
                    if (tokens[rhs].text != "(" && tokens[rhs].text != ")")
                        rhsWithoutParentheses.push_back(rhs);
                    if (tokens[rhs].kind == parser::HdlTokenKind::Identifier &&
                        word != assignment.target)
                        assignment.dependencies.push_back(word);
                    if (tokens[rhs].kind == parser::HdlTokenKind::Identifier)
                        assignment.reconvergenceIdentifiers.push_back(word);
                }
                // Native A-9-6 accepts either AST_BIT_NOT(0x24) or
                // AST_LOGIC_NOT(0x47), but in both cases the root must have
                // exactly one AST_IDENTIFIER(0x13) child.  Source VHDL uses
                // the same `not` token for both predefined overload classes;
                // keep the adapter structural so calls, selections and a
                // second unary operator cannot masquerade as that child.
                assignment.inverted = rhsWithoutParentheses.size() == 2 &&
                    lower(tokens[rhsWithoutParentheses[0]].text) == "not" &&
                    tokens[rhsWithoutParentheses[1]].kind ==
                        parser::HdlTokenKind::Identifier;
                auto rootBegin = index + 2;
                auto rootEnd = end;
                while (rootBegin < rootEnd && tokens[rootBegin].text == "(" &&
                       closeParen(tokens, rootBegin) + 1 == rootEnd) {
                    ++rootBegin;
                    --rootEnd;
                }
                // Determine the source operator corresponding to the direct
                // RHS AST root. Logical and binary arithmetic productions are
                // left-associated, so the last operator at depth zero is the
                // root; unary NOT is a root only at the first token.
                std::optional<std::string> rootOperator;
                if (rootBegin < rootEnd &&
                    lower(tokens[rootBegin].text) == "not") {
                    rootOperator = "not";
                }
                int gateDepth = 0;
                bool hasTopLevelWhen = false;
                for (auto rhs = rootBegin; rhs < rootEnd; ++rhs) {
                    if (tokens[rhs].text == "(") ++gateDepth;
                    else if (tokens[rhs].text == ")" && gateDepth > 0) --gateDepth;
                    else if (gateDepth == 0) {
                        const auto op = lower(tokens[rhs].text);
                        hasTopLevelWhen = hasTopLevelWhen || op == "when";
                        if (combinationalOperators.contains(op) && op != "when")
                            rootOperator = op;
                    }
                }
                if (hasTopLevelWhen) rootOperator = "when";
                const bool directArchitecture =
                    index < directArchitectureStatement.size() &&
                    directArchitectureStatement[index];
                assignment.gated = directArchitecture && rootOperator &&
                    gatingOperators.contains(*rootOperator);
                // The broad native map accepts RHS roots 0x24..0x28,
                // 0x2b..0x2c, 0x3c..0x3f, 0x45..0x47 and AST_WHEN(0xb6).
                // These map to direct NOT/AND/OR/XOR/XNOR/NAND/NOR,
                // binary +,-,*,/ and conditional WHEN. Bare identifiers,
                // calls, shifts and sequential assignments do not propagate.
                static const std::set<std::string_view> relationOperators{
                    "not", "and", "or", "xor", "xnor", "nand", "nor",
                    "when", "+", "-", "*", "/"
                };
                assignment.gatingRelation = directArchitecture && rootOperator &&
                    relationOperators.contains(*rootOperator) &&
                    !((*rootOperator == "+" || *rootOperator == "-") &&
                      lower(tokens[rootBegin].text) == *rootOperator);
                if (assignment.gated)
                    nativeGateCandidates[assignment.target] = assignment.targetToken;
                if (assignment.gatingRelation)
                    nativeGateRelations[assignment.target] = assignment.targetToken;
                if (rootBegin < rootEnd &&
                    lower(tokens[rootBegin].text) == "not") {
                    assignment.combinational = true;
                } else {
                    int rootDepth = 0;
                    for (auto rhs = rootBegin; rhs < rootEnd; ++rhs) {
                        if (tokens[rhs].text == "(") ++rootDepth;
                        else if (tokens[rhs].text == ")" && rootDepth > 0) --rootDepth;
                        else if (rootDepth == 0 &&
                                 combinationalOperators.contains(
                                     lower(tokens[rhs].text))) {
                            const auto op = lower(tokens[rhs].text);
                            if ((op == "+" || op == "-") && rhs == rootBegin)
                                continue;
                            assignment.combinational = true;
                            break;
                        }
                    }
                }
                if (rootBegin < rootEnd &&
                    lower(tokens[rootBegin].text) == "not") {
                    assignment.reconvergenceRoot = true;
                } else {
                    int rootDepth = 0;
                    for (auto rhs = rootBegin; rhs < rootEnd; ++rhs) {
                        if (tokens[rhs].text == "(") ++rootDepth;
                        else if (tokens[rhs].text == ")" && rootDepth > 0) --rootDepth;
                        else if (rootDepth == 0 &&
                                 reconvergenceOperators.contains(
                                     lower(tokens[rhs].text))) {
                            assignment.reconvergenceRoot = true;
                            break;
                        }
                    }
                }
                assignments[assignment.target].push_back(std::move(assignment));
                index = end;
            }

            std::set<std::size_t> reportedReconvergence;
            std::set<std::string> propagatedClockNames;
            for (const auto& [target, drivers] : assignments) {
                if (reconvergenceClocks.contains(target)) continue;
                for (const auto& assignment : drivers) {
                    if (std::ranges::any_of(
                            assignment.reconvergenceIdentifiers,
                            [&](const auto& name) {
                                return reconvergenceClocks.contains(name);
                            })) {
                        propagatedClockNames.insert(target);
                        break;
                    }
                }
            }
            for (const auto& [target, drivers] : assignments) {
                if (!reconvergenceClocks.contains(target)) continue;
                for (const auto& assignment : drivers) {
                    if (!assignment.reconvergenceRoot) continue;
                    const auto relatedLeaves = std::ranges::count_if(
                        assignment.reconvergenceIdentifiers,
                        [&](const auto& name) {
                            return propagatedClockNames.contains(name);
                        });
                    if (relatedLeaves <= 1 ||
                        !reportedReconvergence.insert(assignment.targetToken).second)
                        continue;
                    const auto& token = tokens[assignment.targetToken];
                    emit(result, "GJB9765.4.9.a", source,
                         token.line, token.column,
                         "时钟相关信号经不同路径在 " + token.text + " 处重新汇聚");
                }
            }

            std::set<std::size_t> reportedGating;
            for (const auto& clock : clocks) {
                std::vector<std::string> pending{clock};
                std::set<std::string> visited;
                while (!pending.empty()) {
                    auto signal = std::move(pending.back());
                    pending.pop_back();
                    if (!visited.insert(signal).second) continue;
                    if (const auto candidate = nativeGateCandidates.find(signal);
                        candidate != nativeGateCandidates.end() &&
                        reportedGating.insert(candidate->second).second) {
                        const auto& token = tokens[candidate->second];
                        emit(result, "GJB9765.4.9.c", source,
                             token.line, token.column,
                             "时钟信号 " + token.text + " 由门控逻辑生成");
                    }
                    const auto relation = nativeGateRelations.find(signal);
                    if (relation == nativeGateRelations.end()) continue;
                    const auto drivers = assignments.find(signal);
                    if (drivers == assignments.end()) continue;
                    const auto driver = std::ranges::find_if(
                        drivers->second, [&](const auto& assignment) {
                            return assignment.targetToken == relation->second;
                        });
                    if (driver != drivers->second.end())
                        pending.insert(pending.end(), driver->dependencies.begin(),
                                       driver->dependencies.end());
                }
            }

            std::set<std::size_t> reportedCombinational;
            struct ClockPathViolation {
                unsigned kinds{}; // native return bits: inverter=1, buffer=2
                core::SourceLocation location;
            };
            std::map<std::string, ClockPathViolation> clockPathViolations;
            std::map<std::string, std::set<std::string>> reachableByClock;
            for (const auto& clock : clocks) {
                std::vector<std::string> pending{clock};
                std::set<std::string> visited;
                while (!pending.empty()) {
                    auto signal = std::move(pending.back());
                    pending.pop_back();
                    if (!visited.insert(signal).second) continue;
                    const auto drivers = assignments.find(signal);
                    if (drivers == assignments.end()) continue;
                    for (const auto& assignment : drivers->second) {
                        if (assignment.combinational &&
                            reportedCombinational.insert(assignment.targetToken).second) {
                            const auto& token = tokens[assignment.targetToken];
                            emit(result, "GJB9765.4.9.e", source, token.line, token.column,
                                 "时钟信号 " + token.text + " 由组合逻辑生成");
                        }
                        if (assignment.inverted) {
                            const auto& token = tokens[assignment.targetToken];
                            auto& violation = clockPathViolations[clock];
                            violation.kinds |= 1U;
                            if (violation.location.line == 0)
                                violation.location = {source.path(), token.line, token.column};
                        }
                        pending.insert(pending.end(), assignment.dependencies.begin(),
                                       assignment.dependencies.end());
                    }
                }
                reachableByClock.emplace(clock, std::move(visited));
            }

            // Native A-9-6 recursively resolves user component/entity port
            // bindings.  Build the bounded source equivalent across uniquely
            // resolved VHDL entities: only plain-identifier actuals and direct
            // concurrent identifier/not-identifier transfers participate.
            // Cycles, unresolved/external units, expressions and configuration
            // bindings contribute no proof and remain review-required.
            static const std::set<std::string_view> dedicatedClockPrimitives{
                "ibufg", "ibufgds", "bufg", "bufgp", "bufgce", "bufgmux",
                "bufgdll", "dcm", "inbuf"
            };
            struct HierarchyTransfer {
                std::string output;
                std::string input;
                unsigned kinds{};
            };
            std::vector<std::optional<std::vector<HierarchyTransfer>>> hierarchyCache(
                result.structure.size());
            const std::vector<HierarchyTransfer> emptyHierarchyTransfers;
            const auto hierarchyTransfersFor = [&](auto&& self, std::size_t unitIndex,
                                                    std::set<std::size_t>& active)
                -> const std::vector<HierarchyTransfer>& {
                if (hierarchyCache[unitIndex]) return *hierarchyCache[unitIndex];
                if (!active.insert(unitIndex).second) return emptyHierarchyTransfers;
                const auto& candidate = result.structure[unitIndex];
                struct Edge { std::string source; unsigned kinds{}; };
                std::map<std::string, std::vector<Edge>> edges;
                for (const auto& transfer : candidate.simpleSignalTransfers)
                    edges[lower(transfer.target)].push_back(
                        {lower(transfer.source), transfer.inverted ? 1U : 2U});

                for (const auto& nested : candidate.instances) {
                    if (!nested.resolved || nested.external ||
                        !nested.hasPortConnectionList ||
                        dedicatedClockPrimitives.contains(lower(nested.target))) continue;
                    auto childIndex = result.structure.size();
                    for (std::size_t index = 0; index < result.structure.size(); ++index) {
                        const auto& possible = result.structure[index];
                        if (possible.kind == parser::DesignUnitKind::VhdlEntity &&
                            lower(possible.name) == lower(nested.target)) {
                            childIndex = index;
                            break;
                        }
                    }
                    if (childIndex == result.structure.size() || active.contains(childIndex))
                        continue;
                    const auto& child = result.structure[childIndex];
                    const auto actualFor = [&](std::string_view formal)
                        -> std::optional<std::string> {
                        for (const auto& connection : nested.namedConnections) {
                            if (lower(connection.formal) != lower(std::string(formal)) ||
                                connection.actualIdentifier.empty()) continue;
                            return lower(connection.actualIdentifier);
                        }
                        const auto port = std::ranges::find_if(
                            child.ports, [&](const auto& item) {
                                return lower(item.name) == lower(std::string(formal));
                            });
                        if (port == child.ports.end()) return std::nullopt;
                        const auto ordinal = static_cast<std::size_t>(port - child.ports.begin());
                        if (ordinal >= nested.positionalConnections.size() ||
                            nested.positionalConnections[ordinal].actualIdentifier.empty())
                            return std::nullopt;
                        return lower(nested.positionalConnections[ordinal].actualIdentifier);
                    };
                    for (const auto& relation : self(self, childIndex, active)) {
                        const auto outputActual = actualFor(relation.output);
                        const auto inputActual = actualFor(relation.input);
                        if (outputActual && inputActual)
                            edges[*outputActual].push_back({*inputActual, relation.kinds});
                    }
                }

                std::map<std::pair<std::string, std::string>, unsigned> relations;
                for (const auto& outputPort : candidate.ports) {
                    if (outputPort.direction != parser::PortDirection::Output) continue;
                    for (const auto& inputPort : candidate.ports) {
                        if (inputPort.direction != parser::PortDirection::Input) continue;
                        const auto output = lower(outputPort.name);
                        const auto input = lower(inputPort.name);
                        std::vector<std::pair<std::string, unsigned>> pending{{output, 0U}};
                        std::set<std::pair<std::string, unsigned>> visited;
                        while (!pending.empty()) {
                            const auto [signal, kinds] = std::move(pending.back());
                            pending.pop_back();
                            if (!visited.insert({signal, kinds}).second) continue;
                            if (signal == input && kinds != 0)
                                relations[{output, input}] |= kinds;
                            const auto drivers = edges.find(signal);
                            if (drivers == edges.end()) continue;
                            for (const auto& edge : drivers->second)
                                pending.emplace_back(edge.source, kinds | edge.kinds);
                        }
                    }
                }
                std::vector<HierarchyTransfer> recovered;
                recovered.reserve(relations.size());
                for (const auto& [ports, kinds] : relations)
                    recovered.push_back({ports.first, ports.second, kinds});
                active.erase(unitIndex);
                hierarchyCache[unitIndex] = std::move(recovered);
                return *hierarchyCache[unitIndex];
            };
            for (const auto& instance : unit.instances) {
                if (!instance.resolved || instance.external ||
                    !instance.hasPortConnectionList) continue;
                if (dedicatedClockPrimitives.contains(lower(instance.target))) continue;
                auto childIndex = result.structure.size();
                for (std::size_t index = 0; index < result.structure.size(); ++index) {
                    const auto& candidate = result.structure[index];
                    if (candidate.kind == parser::DesignUnitKind::VhdlEntity &&
                        lower(candidate.name) == lower(instance.target)) {
                        childIndex = index;
                        break;
                    }
                }
                if (childIndex == result.structure.size()) continue;
                const auto& child = result.structure[childIndex];

                const auto actualFor = [&](std::string_view formal)
                    -> std::optional<std::string> {
                    for (const auto& connection : instance.namedConnections)
                        if (lower(connection.formal) == lower(std::string(formal)) &&
                            !connection.actualIdentifier.empty())
                            return lower(connection.actualIdentifier);
                    const auto port = std::ranges::find_if(
                        child.ports, [&](const auto& item) {
                            return lower(item.name) == lower(std::string(formal));
                        });
                    if (port == child.ports.end()) return std::nullopt;
                    const auto ordinal = static_cast<std::size_t>(port - child.ports.begin());
                    if (ordinal < instance.positionalConnections.size() &&
                        !instance.positionalConnections[ordinal].actualIdentifier.empty())
                        return lower(instance.positionalConnections[ordinal].actualIdentifier);
                    return std::nullopt;
                };
                std::set<std::size_t> active;
                for (const auto& transfer : hierarchyTransfersFor(
                         hierarchyTransfersFor, childIndex, active)) {
                    const auto outputActual = actualFor(transfer.output);
                    const auto inputActual = actualFor(transfer.input);
                    if (!outputActual || !inputActual) continue;
                    for (const auto& [clock, reachable] : reachableByClock) {
                        if (!reachable.contains(*outputActual)) continue;
                        auto& violation = clockPathViolations[clock];
                        violation.kinds |= transfer.kinds;
                        if (violation.location.line == 0) violation.location = instance.location;
                    }
                }
            }

            for (const auto& [clock, violation] : clockPathViolations) {
                if (violation.kinds == 0) continue;
                const auto inserted = violation.kinds == 1 ? "反相器" :
                    violation.kinds == 2 ? "缓冲器" : "反相器和缓冲器";
                emit(result, "GJB9765.4.9.j", source,
                     violation.location.line, violation.location.column,
                     "时钟信号 " + clock + " 的路径中插入了" + inserted);
            }
        }
    }
}

void checkVhdlRippleClocks(AnalysisResult& result, const core::SourceFile& source,
                           const std::vector<parser::HdlToken>& tokens) {
    struct ArchitectureRange {
        std::string entity;
        std::size_t begin{};
        std::size_t end{};
    };
    std::vector<ArchitectureRange> architectures;
    for (std::size_t token = 0; token + 3 < tokens.size(); ++token) {
        if (lower(tokens[token].text) == "architecture" &&
            lower(tokens[token + 2].text) == "of" &&
            (token == 0 || lower(tokens[token - 1].text) != "end"))
            architectures.push_back(
                {lower(tokens[token + 3].text), token, tokens.size()});
    }
    for (std::size_t index = 0; index + 1 < architectures.size(); ++index)
        architectures[index].end = architectures[index + 1].begin;

    const auto sourcePathNorm = source.path().lexically_normal();
    for (const auto& unit : result.structure) {
        if (unit.kind != parser::DesignUnitKind::VhdlEntity ||
            unit.location.file.lexically_normal() != sourcePathNorm) continue;
        // Pre-collect sorted sequential process byte offsets in this file for O(log P) lookup!
        std::vector<std::size_t> seqOffsets;
        seqOffsets.reserve(unit.sequentialProcesses.size());
        for (const auto& candidate : unit.sequentialProcesses) {
            if (candidate.location.file == source.path() ||
                candidate.location.file.lexically_normal() == sourcePathNorm) {
                seqOffsets.push_back(candidate.location.byteOffset);
            }
        }
        std::ranges::sort(seqOffsets);

        struct ProcessRange {
            std::size_t begin{};
            std::size_t end{};
            std::size_t firstOffset{};
            std::size_t lastOffset{};
        };
        std::vector<ProcessRange> directSequentialProcesses;
        for (const auto& architecture : architectures) {
            if (architecture.entity != lower(unit.name)) continue;
            const auto direct = vhdlDirectArchitectureTokenMask(
                tokens, architecture.begin, architecture.end);
            for (auto process = architecture.begin; process < architecture.end;
                 ++process) {
                if (!ir::asciiEqualInsensitive(tokens[process].text, "process") || !direct[process])
                    continue;
                auto end = process + 1;
                while (end + 1 < architecture.end &&
                       !(ir::asciiEqualInsensitive(tokens[end].text, "end") &&
                         ir::asciiEqualInsensitive(tokens[end + 1].text, "process"))) ++end;
                if (end + 1 >= architecture.end) continue;
                end += 2;
                const auto firstOffset = tokens[process].offset;
                const auto lastOffset =
                    tokens[end - 1].offset + tokens[end - 1].text.size();
                const auto it = std::ranges::lower_bound(seqOffsets, firstOffset);
                const bool sequential = (it != seqOffsets.end() && *it < lastOffset);
                if (sequential)
                    directSequentialProcesses.push_back(
                        {process, end, firstOffset, lastOffset});
                process = end - 1;
            }
        }

        std::set<std::string> clocks;
        for (const auto& clock : unit.clocks) {
            if (clock.location.file != source.path() &&
                clock.location.file.lexically_normal() != sourcePathNorm)
                continue;
            const auto it = std::upper_bound(
                directSequentialProcesses.begin(), directSequentialProcesses.end(),
                clock.location.byteOffset,
                [](std::size_t off, const ProcessRange& pr) { return off < pr.firstOffset; });
            const bool fromDirectProcess = (it != directSequentialProcesses.begin() &&
                                            clock.location.byteOffset < std::prev(it)->lastOffset);
            if (fromDirectProcess) clocks.insert(lower(clock.signal));
        }
        if (clocks.empty()) continue;

        std::set<std::size_t> reported;
        for (const auto& process : directSequentialProcesses) {
            for (auto index = process.begin + 1; index + 1 < process.end; ++index) {
                if (tokens[index].kind != parser::HdlTokenKind::Identifier ||
                    tokens[index + 1].text != "<=") continue;
                const auto previous = index == process.begin + 1
                    ? std::string{} : lower(tokens[index - 1].text);
                if (index != process.begin + 1 && tokens[index - 1].text != ";" &&
                    tokens[index - 1].text != ":" && previous != "begin" &&
                    previous != "then" && previous != "else" && previous != "loop" &&
                    previous != "select") continue;
                const auto name = lower(tokens[index].text);
                if (!clocks.contains(name) || !reported.insert(tokens[index].offset).second) continue;
                emit(result, "GJB9765.4.9.g", source,
                     tokens[index].line, tokens[index].column,
                     "触发器输出 " + tokens[index].text + " 被用作后级时钟");
            }
        }
    }
}

void checkVhdlMultipleClockDomains(AnalysisResult& result,
                                   const core::SourceFile& source,
                                   const AnalysisOptions& options) {
    const auto tokensPtr = standardTokensView(source);
    const auto& tokens = *tokensPtr;
    for (const auto& unit : result.structure) {
        if (unit.kind != parser::DesignUnitKind::VhdlEntity ||
            unit.location.file.lexically_normal() != source.path().lexically_normal()) continue;
        if (options.topModule && !selectedTop(unit, options)) continue;

        std::map<std::string, std::string> aliases;
        std::size_t architecture = tokens.size();
        for (std::size_t i = 0; i + 3 < tokens.size(); ++i) {
            if (lower(tokens[i].text) == "architecture" &&
                lower(tokens[i + 2].text) == "of" &&
                lower(tokens[i + 3].text) == lower(unit.name)) {
                architecture = i;
                break;
            }
        }
        if (architecture != tokens.size()) {
            auto end = architecture + 1;
            while (end < tokens.size() &&
                   lower(tokens[end].text) != "architecture") ++end;
            int processDepth = 0;
            for (auto i = architecture + 1; i + 3 < end; ++i) {
                const auto word = lower(tokens[i].text);
                if (word == "process") {
                    if (i > architecture + 1 && lower(tokens[i - 1].text) == "end") {
                        if (processDepth > 0) --processDepth;
                    } else {
                        ++processDepth;
                    }
                    continue;
                }
                if (processDepth != 0 ||
                    tokens[i].kind != parser::HdlTokenKind::Identifier ||
                    tokens[i + 1].text != "<=") continue;
                auto rhs = i + 2;
                if (lower(tokens[rhs].text) == "not") ++rhs;
                if (rhs + 1 >= end ||
                    tokens[rhs].kind != parser::HdlTokenKind::Identifier ||
                    tokens[rhs + 1].text != ";") continue;
                aliases[lower(tokens[i].text)] = lower(tokens[rhs].text);
                i = rhs;
            }
        }
        const auto canonical = [&](std::string signal) {
            signal = lower(std::move(signal));
            std::set<std::string> visited;
            while (visited.insert(signal).second) {
                const auto alias = aliases.find(signal);
                if (alias == aliases.end()) break;
                signal = alias->second;
            }
            return signal;
        };
        std::set<std::string> domains;
        for (const auto& clock : unit.clocks) {
            if (clock.location.file.lexically_normal() != source.path().lexically_normal()) continue;
            domains.insert(canonical(clock.signal));
        }
        if (domains.size() <= 1) continue;
        emit(result, "GJB9765.4.9.h", source,
             unit.location.line, unit.location.column,
             "设计单元 " + unit.name + " 使用多个时钟域");
    }
}

std::set<std::string> vhdlNativeStaticActionNames(
    const std::vector<parser::HdlToken>& tokens,
    std::size_t architecture, std::size_t limit,
    const parser::DesignUnitInfo& unit) {
    std::set<std::string> names;
    for (const auto& parameter : unit.parameters)
        names.insert(lower(parameter.name));

    auto headerIs = architecture + 1;
    while (headerIs < limit && lower(tokens[headerIs].text) != "is") ++headerIs;
    if (headerIs >= limit) return names;

    auto bodyBegin = limit;
    for (auto cursor = headerIs + 1; cursor < limit; ++cursor) {
        const auto word = lower(tokens[cursor].text);
        if (word == "package" &&
            (cursor == 0 || lower(tokens[cursor - 1].text) != "end")) {
            auto nameToken = cursor + 1;
            if (nameToken < limit && lower(tokens[nameToken].text) == "body")
                ++nameToken;
            const auto packageName = nameToken < limit
                ? lower(tokens[nameToken].text) : std::string{};
            auto ending = nameToken + 1;
            for (; ending + 1 < limit; ++ending) {
                if (lower(tokens[ending].text) != "end") continue;
                const auto next = lower(tokens[ending + 1].text);
                if (next == "package" || next == packageName ||
                    tokens[ending + 1].text == ";") break;
            }
            cursor = std::min(ending + 1, limit - 1);
            continue;
        }
        if ((word == "function" || word == "procedure") &&
            (cursor == 0 || lower(tokens[cursor - 1].text) != "end")) {
            auto marker = cursor + 1;
            int parentheses = 0;
            for (; marker < limit; ++marker) {
                if (tokens[marker].text == "(") ++parentheses;
                else if (tokens[marker].text == ")" && parentheses > 0)
                    --parentheses;
                else if (parentheses == 0 &&
                         (lower(tokens[marker].text) == "is" ||
                          tokens[marker].text == ";")) break;
            }
            if (marker < limit && lower(tokens[marker].text) == "is") {
                auto ending = marker + 1;
                for (; ending + 1 < limit; ++ending) {
                    if (lower(tokens[ending].text) != "end") continue;
                    const auto next = lower(tokens[ending + 1].text);
                    if (next == word || tokens[ending + 1].text == ";") break;
                }
                cursor = std::min(ending + 1, limit - 1);
            } else if (marker < limit) {
                cursor = marker;
            }
            continue;
        }
        if (word == "begin") {
            bodyBegin = cursor;
            break;
        }
    }
    if (bodyBegin == limit) return names;

    for (auto declaration = headerIs + 1; declaration < bodyBegin; ++declaration) {
        const auto word = lower(tokens[declaration].text);
        if (word == "package" &&
            (declaration == 0 || lower(tokens[declaration - 1].text) != "end")) {
            auto nameToken = declaration + 1;
            if (nameToken < bodyBegin && lower(tokens[nameToken].text) == "body")
                ++nameToken;
            const auto packageName = nameToken < bodyBegin
                ? lower(tokens[nameToken].text) : std::string{};
            auto ending = nameToken + 1;
            for (; ending + 1 < bodyBegin; ++ending) {
                if (lower(tokens[ending].text) != "end") continue;
                const auto next = lower(tokens[ending + 1].text);
                if (next == "package" || next == packageName ||
                    tokens[ending + 1].text == ";") break;
            }
            declaration = std::min(ending + 1, bodyBegin - 1);
            continue;
        }
        if ((word == "function" || word == "procedure") &&
            (declaration == 0 || lower(tokens[declaration - 1].text) != "end")) {
            auto marker = declaration + 1;
            int parentheses = 0;
            for (; marker < bodyBegin; ++marker) {
                if (tokens[marker].text == "(") ++parentheses;
                else if (tokens[marker].text == ")" && parentheses > 0)
                    --parentheses;
                else if (parentheses == 0 &&
                         (lower(tokens[marker].text) == "is" ||
                          tokens[marker].text == ";")) break;
            }
            if (marker < bodyBegin && lower(tokens[marker].text) == "is") {
                auto ending = marker + 1;
                for (; ending + 1 < bodyBegin; ++ending) {
                    if (lower(tokens[ending].text) != "end") continue;
                    const auto next = lower(tokens[ending + 1].text);
                    if (next == word || tokens[ending + 1].text == ";") break;
                }
                declaration = std::min(ending + 1, bodyBegin - 1);
            } else if (marker < bodyBegin) {
                declaration = marker;
            }
            continue;
        }
        if (word == "constant") {
            auto colon = declaration + 1;
            while (colon < bodyBegin && tokens[colon].text != ":" &&
                   tokens[colon].text != ";") ++colon;
            if (colon < bodyBegin && tokens[colon].text == ":")
                for (auto name = declaration + 1; name < colon; ++name)
                    if (tokens[name].kind == parser::HdlTokenKind::Identifier)
                        names.insert(lower(tokens[name].text));
            while (declaration < bodyBegin && tokens[declaration].text != ";")
                ++declaration;
            continue;
        }
        if (word == "type") {
            auto isToken = declaration + 1;
            auto semicolon = isToken;
            while (semicolon < bodyBegin && tokens[semicolon].text != ";")
                ++semicolon;
            while (isToken < semicolon && lower(tokens[isToken].text) != "is")
                ++isToken;
            if (isToken + 1 < semicolon && tokens[isToken + 1].text == "(") {
                const auto close = closeParen(tokens, isToken + 1);
                if (close < semicolon)
                    for (auto literal = isToken + 2; literal < close; ++literal)
                        if (tokens[literal].kind == parser::HdlTokenKind::Identifier)
                            names.insert(lower(tokens[literal].text));
            }
            declaration = semicolon;
        }
    }
    return names;
}

bool vhdlNativeStaticLiteralAtom(const std::vector<parser::HdlToken>& tokens,
                                 std::size_t begin, std::size_t end) {
    if (begin >= end) return false;
    if (end == begin + 1) {
        const auto& item = tokens[begin];
        const auto& value = item.text;
        return item.kind == parser::HdlTokenKind::Number ||
            item.kind == parser::HdlTokenKind::String ||
            (value.size() >= 2 &&
             ((value.front() == '\'' && value.back() == '\'') ||
              (value.front() == '"' && value.back() == '"')));
    }
    const bool character = end == begin + 3 && tokens[begin].text == "'" &&
        tokens[begin + 2].text == "'" &&
        tokens[begin + 1].offset == tokens[begin].offset + 1 &&
        tokens[begin + 2].offset == tokens[begin + 1].offset +
            tokens[begin + 1].text.size();
    const bool joinedCharacter = end == begin + 2 && tokens[begin].text == "'" &&
        tokens[begin + 1].kind == parser::HdlTokenKind::Number &&
        tokens[begin + 1].text.size() == 2 &&
        tokens[begin + 1].text.back() == '\'' &&
        tokens[begin + 1].offset == tokens[begin].offset + 1;
    return character || joinedCharacter;
}

bool vhdlNativeStaticRhs(const std::vector<parser::HdlToken>& tokens,
                         std::size_t begin, std::size_t end,
                         const std::set<std::string>& staticNames) {
    while (begin < end && tokens[begin].text == "(" &&
           closeParen(tokens, begin) + 1 == end) {
        ++begin;
        --end;
    }
    if (vhdlNativeStaticLiteralAtom(tokens, begin, end)) return true;
    if (end == begin + 1 &&
        tokens[begin].kind == parser::HdlTokenKind::Identifier &&
        staticNames.contains(lower(tokens[begin].text))) return true;
    if (begin + 2 < end && lower(tokens[begin].text) == "others" &&
        tokens[begin + 1].text == "=>") return true;

    std::vector<std::pair<std::size_t, std::size_t>> atoms;
    auto atom = begin;
    int depth = 0;
    for (auto cursor = begin; cursor <= end; ++cursor) {
        if (cursor < end && tokens[cursor].text == "(") ++depth;
        else if (cursor < end && tokens[cursor].text == ")" && depth > 0) --depth;
        const bool separator = cursor == end ||
            (depth == 0 && (tokens[cursor].text == "&" ||
                            tokens[cursor].text == ","));
        if (!separator) continue;
        atoms.push_back({atom, cursor});
        atom = cursor + 1;
    }
    return atoms.size() > 1 && std::ranges::all_of(atoms, [&](const auto& item) {
        return vhdlNativeStaticLiteralAtom(tokens, item.first, item.second);
    });
}

bool hasVhdlNativeStaticAssignment(
    const std::vector<parser::HdlToken>& tokens,
    std::size_t begin, std::size_t limit,
    const std::set<std::string>& staticNames) {
    for (auto token = begin; token + 2 < limit; ++token) {
        std::size_t rhs = token + 2;
        if (tokens[token + 1].text == "<=") {
            // already positioned
        } else if (token + 3 < limit && tokens[token + 1].text == "<" &&
                   tokens[token + 2].text == "=" &&
                   tokens[token + 2].offset == tokens[token + 1].offset + 1) {
            rhs = token + 3;
        } else {
            continue;
        }
        auto finish = rhs;
        while (finish < limit && tokens[finish].text != ";") ++finish;
        if (finish < limit && vhdlNativeStaticRhs(tokens, rhs, finish, staticNames))
            return true;
    }
    return false;
}

#include "analysis/vhdl_native_clock_relations.inc"

void checkVhdlClockAsControl(AnalysisResult& result, const core::SourceFile& source,
                             const std::vector<parser::HdlToken>& tokens) {
    struct Range { std::string entity; std::size_t begin; std::size_t end; };
    std::vector<Range> ranges;
    for (std::size_t i = 0; i + 3 < tokens.size(); ++i) {
        if (lower(tokens[i].text) == "architecture" &&
            lower(tokens[i + 2].text) == "of")
            ranges.push_back({lower(tokens[i + 3].text), i, tokens.size()});
    }
    for (std::size_t i = 0; i + 1 < ranges.size(); ++i)
        ranges[i].end = ranges[i + 1].begin;

    for (const auto& unit : result.structure) {
        if (unit.kind != parser::DesignUnitKind::VhdlEntity ||
            unit.location.file.lexically_normal() != source.path().lexically_normal()) continue;
        std::set<std::string> clocks;
        for (const auto& clock : unit.clocks) {
            if (clock.location.file.lexically_normal() == source.path().lexically_normal())
                clocks.insert(lower(clock.signal));
        }
        if (clocks.empty()) continue;

        for (const auto& range : ranges) {
            if (range.entity != lower(unit.name)) continue;

            std::set<std::string> admittedClocks;
            std::set<std::size_t> relationLines;
            const auto directArchitectureToken = vhdlDirectArchitectureTokenMask(
                tokens, range.begin, range.end);
            const auto staticActionNames = vhdlNativeStaticActionNames(
                tokens, range.begin, range.end, unit);
            for (auto process = range.begin; process < range.end; ++process) {
                if (lower(tokens[process].text) != "process" ||
                    !directArchitectureToken[process] ||
                    (process > range.begin && lower(tokens[process - 1].text) == "end"))
                    continue;
                auto end = process + 1;
                while (end + 1 < range.end &&
                       !(lower(tokens[end].text) == "end" &&
                         lower(tokens[end + 1].text) == "process")) ++end;
                if (end + 1 >= range.end) continue;
                auto body = process + 1;
                int parentheses = 0;
                for (; body < end; ++body) {
                    if (tokens[body].text == "(") ++parentheses;
                    else if (tokens[body].text == ")" && parentheses > 0) --parentheses;
                    if (parentheses == 0 && lower(tokens[body].text) == "begin") {
                        ++body;
                        break;
                    }
                }
                if (body >= end) {
                    process = end + 1;
                    continue;
                }

                struct SourceIf { std::size_t begin{}, end{}; };
                std::vector<SourceIf> sourceIfs;
                std::optional<std::size_t> topLevelIf;
                unsigned ifDepth = 0;
                unsigned caseDepth = 0;
                unsigned loopDepth = 0;
                for (auto token = body; token + 1 < end; ++token) {
                    const auto word = lower(tokens[token].text);
                    if (word == "end") {
                        const auto closing = lower(tokens[token + 1].text);
                        if (closing == "if" && ifDepth != 0) {
                            --ifDepth;
                            if (ifDepth == 0 && topLevelIf) {
                                sourceIfs.push_back({*topLevelIf, token});
                                topLevelIf.reset();
                            }
                        } else if (closing == "case" && caseDepth != 0) {
                            --caseDepth;
                        } else if (closing == "loop" && loopDepth != 0) {
                            --loopDepth;
                        }
                        if (closing == "if" || closing == "case" || closing == "loop")
                            ++token;
                        continue;
                    }
                    if (word == "if") {
                        if (ifDepth == 0 && caseDepth == 0 && loopDepth == 0)
                            topLevelIf = token;
                        ++ifDepth;
                    } else if (word == "case") {
                        ++caseDepth;
                    } else if (word == "loop") {
                        ++loopDepth;
                    }
                }

                for (const auto& sourceIf : sourceIfs) {
                    auto firstThen = sourceIf.begin + 1;
                    int conditionDepth = 0;
                    for (; firstThen < sourceIf.end; ++firstThen) {
                        if (tokens[firstThen].text == "(") ++conditionDepth;
                        else if (tokens[firstThen].text == ")" && conditionDepth > 0)
                            --conditionDepth;
                        if (conditionDepth == 0 &&
                            lower(tokens[firstThen].text) == "then") break;
                    }
                    if (firstThen >= sourceIf.end) continue;

                    const auto mainEdge = findFirstVhdlEdgeCondition(
                        source, tokens, sourceIf.begin + 1, firstThen);
                    if (mainEdge.status == VhdlEdgeConditionStatus::Matched) {
                        if (clocks.contains(mainEdge.clockName)) {
                            admittedClocks.insert(mainEdge.clockName); // relation key 2
                            relationLines.insert(tokens[sourceIf.begin].line);
                            if (firstThen + 1 < sourceIf.end &&
                                lower(tokens[firstThen + 1].text) == "if")
                                relationLines.insert(tokens[firstThen + 1].line);
                        }
                        continue;
                    }

                    std::vector<std::size_t> elsifTokens;
                    std::size_t elseToken = sourceIf.end;
                    unsigned nestedIf = 0;
                    for (auto token = firstThen + 1; token < sourceIf.end; ++token) {
                        const auto word = lower(tokens[token].text);
                        if (word == "end" && token + 1 < sourceIf.end &&
                            lower(tokens[token + 1].text) == "if") {
                            if (nestedIf != 0) --nestedIf;
                            ++token;
                            continue;
                        }
                        if (word == "if") {
                            ++nestedIf;
                        } else if (nestedIf == 0 && word == "elsif") {
                            elsifTokens.push_back(token);
                        } else if (nestedIf == 0 && word == "else") {
                            elseToken = token;
                            break;
                        }
                    }
                    const auto firstBranchEnd = !elsifTokens.empty()
                        ? elsifTokens.front()
                        : elseToken < sourceIf.end ? elseToken : sourceIf.end;
                    bool staticAction = hasVhdlNativeStaticAssignment(
                        tokens, firstThen + 1, firstBranchEnd, staticActionNames);
                    std::optional<VhdlEdgeCondition> relationEdge;
                    std::size_t extraEdges = 0;
                    for (std::size_t branch = 0; branch < elsifTokens.size(); ++branch) {
                        const auto elsifToken = elsifTokens[branch];
                        const auto branchEnd = branch + 1 < elsifTokens.size()
                            ? elsifTokens[branch + 1]
                            : elseToken < sourceIf.end ? elseToken : sourceIf.end;
                        auto thenToken = elsifToken + 1;
                        conditionDepth = 0;
                        for (; thenToken < branchEnd; ++thenToken) {
                            if (tokens[thenToken].text == "(") ++conditionDepth;
                            else if (tokens[thenToken].text == ")" && conditionDepth > 0)
                                --conditionDepth;
                            if (conditionDepth == 0 &&
                                lower(tokens[thenToken].text) == "then") break;
                        }
                        if (thenToken >= branchEnd) continue;
                        const auto edge = findFirstVhdlEdgeCondition(
                            source, tokens, elsifToken + 1, thenToken);
                        if (edge.status == VhdlEdgeConditionStatus::Matched) {
                            if (relationEdge) ++extraEdges;
                            else relationEdge = edge;
                        } else if (extraEdges == 0) {
                            staticAction = staticAction || hasVhdlNativeStaticAssignment(
                                tokens, thenToken + 1, branchEnd, staticActionNames);
                        }
                    }

                    // The native ELSE loop overwrites its source-IF pointer;
                    // only the last direct linked IF and only its main
                    // condition participate. CASE/LOOP-nested IFs are not
                    // direct links at this level.
                    std::optional<SourceIf> linkedElseIf;
                    if (elseToken < sourceIf.end) {
                        std::optional<std::size_t> directIf;
                        unsigned elseIfDepth = 0;
                        unsigned elseCaseDepth = 0;
                        unsigned elseLoopDepth = 0;
                        for (auto token = elseToken + 1; token + 1 < sourceIf.end;
                             ++token) {
                            const auto word = lower(tokens[token].text);
                            if (word == "end") {
                                const auto closing = lower(tokens[token + 1].text);
                                if (closing == "if" && elseIfDepth != 0) {
                                    --elseIfDepth;
                                    if (elseIfDepth == 0 && directIf) {
                                        linkedElseIf = SourceIf{*directIf, token};
                                        directIf.reset();
                                    }
                                } else if (closing == "case" && elseCaseDepth != 0) {
                                    --elseCaseDepth;
                                } else if (closing == "loop" && elseLoopDepth != 0) {
                                    --elseLoopDepth;
                                }
                                if (closing == "if" || closing == "case" ||
                                    closing == "loop") ++token;
                                continue;
                            }
                            if (word == "if") {
                                if (elseIfDepth == 0 && elseCaseDepth == 0 &&
                                    elseLoopDepth == 0) directIf = token;
                                ++elseIfDepth;
                            } else if (word == "case") {
                                ++elseCaseDepth;
                            } else if (word == "loop") {
                                ++elseLoopDepth;
                            }
                        }
                    }
                    if (linkedElseIf) {
                        auto linkedThen = linkedElseIf->begin + 1;
                        conditionDepth = 0;
                        for (; linkedThen < linkedElseIf->end; ++linkedThen) {
                            if (tokens[linkedThen].text == "(") ++conditionDepth;
                            else if (tokens[linkedThen].text == ")" && conditionDepth > 0)
                                --conditionDepth;
                            if (conditionDepth == 0 &&
                                lower(tokens[linkedThen].text) == "then") break;
                        }
                        if (linkedThen < linkedElseIf->end) {
                            const auto edge = findFirstVhdlEdgeCondition(
                                source, tokens, linkedElseIf->begin + 1, linkedThen);
                            if (edge.status == VhdlEdgeConditionStatus::Matched) {
                                if (relationEdge) ++extraEdges;
                                else relationEdge = edge;
                            } else if (extraEdges == 0) {
                                staticAction = staticAction || hasVhdlNativeStaticAssignment(
                                    tokens, linkedElseIf->begin, linkedElseIf->end,
                                    staticActionNames);
                            }
                        }
                    }

                    if (!staticAction || !relationEdge ||
                        !clocks.contains(relationEdge->clockName)) continue;
                    admittedClocks.insert(relationEdge->clockName); // relation key 1
                    relationLines.insert(tokens[sourceIf.begin].line);
                    for (const auto elsifToken : elsifTokens)
                        relationLines.insert(tokens[elsifToken].line);
                    if (linkedElseIf)
                        relationLines.insert(tokens[linkedElseIf->begin].line);
                }
                process = end + 1;
            }
            clocks = std::move(admittedClocks);
            if (clocks.empty()) continue;

            for (auto process = range.begin; process < range.end; ++process) {
                if (lower(tokens[process].text) != "process" ||
                    !directArchitectureToken[process]) continue;
                auto end = process + 1;
                while (end + 1 < range.end &&
                       !(lower(tokens[end].text) == "end" &&
                         lower(tokens[end + 1].text) == "process")) ++end;
                if (end + 1 >= range.end) continue;
                for (auto i = process + 1; i + 2 < end; ++i) {
                    const auto keyword = lower(tokens[i].text);
                    const bool conditional = keyword == "if" || keyword == "elsif";
                    const bool selector = keyword == "case" &&
                        !(i > process && lower(tokens[i - 1].text) == "end");
                    if (!conditional && !selector) continue;
                    if (relationLines.contains(tokens[i].line)) continue;

                    std::size_t expressionEnd = i + 1;
                    int depth = 0;
                    for (; expressionEnd < end; ++expressionEnd) {
                        const auto text = lower(tokens[expressionEnd].text);
                        if (text == "(") ++depth;
                        else if (text == ")" && depth > 0) --depth;
                        if (depth == 0 &&
                            ((conditional && text == "then") ||
                             (selector && text == "is"))) break;
                    }
                    if (expressionEnd >= end || expressionEnd == i + 1) continue;

                    bool unsupported = false;
                    bool hasEvent = false;
                    bool hasLogicalJoin = false;
                    bool hasEquality = false;
                    std::map<std::string, std::size_t> occurrences;
                    for (auto j = i + 1; j < expressionEnd; ++j) {
                        const auto text = lower(tokens[j].text);
                        hasEvent = hasEvent || text == "event";
                        hasLogicalJoin = hasLogicalJoin || text == "and" || text == "or";
                        hasEquality = hasEquality || text == "=";
                        if (text == "xor" || text == "xnor" || text == "nand" ||
                            text == "nor" || text == "/=" || text == "<" ||
                            text == ">" || text == "<=" || text == ">=" ||
                            text == "+" || text == "-" || text == "*" ||
                            text == "/" || text == "mod" || text == "rem")
                            unsupported = true;
                        if (tokens[j].kind == parser::HdlTokenKind::Identifier)
                            ++occurrences[text];
                    }
                    if (unsupported) continue;

                    bool nativeEdgeIdiom = false;
                    if (hasEvent && hasLogicalJoin && hasEquality) {
                        for (const auto& clock : clocks)
                            nativeEdgeIdiom = nativeEdgeIdiom || occurrences[clock] >= 2;
                    }
                    if (nativeEdgeIdiom) continue;

                    std::vector<bool> callStack;
                    int callDepth = 0;
                    std::set<std::string> emittedNames;
                    for (auto j = i + 1; j < expressionEnd; ++j) {
                        const auto text = lower(tokens[j].text);
                        if (text == "(") {
                            const bool call = j > i + 1 &&
                                tokens[j - 1].kind == parser::HdlTokenKind::Identifier &&
                                lower(tokens[j - 1].text) != "not";
                            callStack.push_back(call);
                            if (call) ++callDepth;
                            continue;
                        }
                        if (text == ")") {
                            if (!callStack.empty()) {
                                if (callStack.back()) --callDepth;
                                callStack.pop_back();
                            }
                            continue;
                        }
                        if (callDepth != 0 ||
                            tokens[j].kind != parser::HdlTokenKind::Identifier ||
                            !clocks.contains(text)) continue;
                        if (j + 1 < expressionEnd && lower(tokens[j + 1].text) == "(")
                            continue;
                        if (!emittedNames.insert(text).second) continue;
                        const auto& control = tokens[j];
                        emit(result, "GJB9765.4.9.b", source,
                             control.line, control.column,
                             "时钟信号 " + control.text + " 被用作条件控制信号");
                    }
                }
                process = end + 1;
            }

            // A separate native branch scans every AST_ASSIGN_LE(0x56) whose
            // RHS root is AST_WHEN(0xb6). For each direct AST_COND child it
            // admits only a direct identifier or the first operand of a
            // binary AST_EQ(0x36); it does not call the general IF-condition
            // collector. Mirror that deliberately narrower candidate source.
            for (std::size_t assignment = range.begin;
                 assignment + 2 < range.end; ++assignment) {
                std::size_t rhs = assignment + 1;
                if (tokens[assignment].text == "<=") {
                    // combined token, if supplied by a future lexer
                } else if (tokens[assignment].text == "<" &&
                           tokens[assignment + 1].text == "=" &&
                           tokens[assignment + 1].offset ==
                               tokens[assignment].offset + 1) {
                    rhs = assignment + 2;
                } else {
                    continue;
                }
                auto statementEnd = rhs;
                int parentheses = 0;
                for (; statementEnd < range.end; ++statementEnd) {
                    if (tokens[statementEnd].text == "(") ++parentheses;
                    else if (tokens[statementEnd].text == ")" && parentheses > 0)
                        --parentheses;
                    if (parentheses == 0 && tokens[statementEnd].text == ";") break;
                }
                if (statementEnd >= range.end) continue;
                for (auto when = rhs; when < statementEnd; ++when) {
                    if (lower(tokens[when].text) != "when") continue;
                    auto conditionBegin = when + 1;
                    auto conditionEnd = conditionBegin;
                    int conditionDepth = 0;
                    for (; conditionEnd < statementEnd; ++conditionEnd) {
                        if (tokens[conditionEnd].text == "(") ++conditionDepth;
                        else if (tokens[conditionEnd].text == ")" && conditionDepth > 0)
                            --conditionDepth;
                        if (conditionDepth == 0 &&
                            lower(tokens[conditionEnd].text) == "else") break;
                    }
                    if (conditionEnd >= statementEnd) continue;
                    while (conditionEnd > conditionBegin + 1 &&
                           tokens[conditionBegin].text == "(" &&
                           tokens[conditionEnd - 1].text == ")") {
                        ++conditionBegin;
                        --conditionEnd;
                    }
                    std::size_t candidate = conditionEnd;
                    if (conditionEnd == conditionBegin + 1 &&
                        tokens[conditionBegin].kind == parser::HdlTokenKind::Identifier) {
                        candidate = conditionBegin;
                    } else if (conditionEnd > conditionBegin + 2 &&
                               tokens[conditionBegin].kind == parser::HdlTokenKind::Identifier &&
                               tokens[conditionBegin + 1].text == "=") {
                        candidate = conditionBegin;
                    }
                    if (candidate == conditionEnd ||
                        !clocks.contains(lower(tokens[candidate].text))) continue;
                    const auto& control = tokens[candidate];
                    emit(result, "GJB9765.4.9.b", source,
                         control.line, control.column,
                         "时钟信号 " + control.text +
                             " 被用作条件信号赋值的控制条件");
                }
                assignment = statementEnd;
            }
        }
    }
}


} // namespace fpga::analysis::eval_internal
