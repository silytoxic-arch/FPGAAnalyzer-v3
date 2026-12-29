#include "analysis/standard_evaluator_internal.h"
#if defined(FPGA_HAS_RUST_KERNEL)
#include "rust_bridge/fpga_rust_ffi.h"
#endif
#include "core/platform_path.h"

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

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace fpga::analysis::eval_internal {
struct FixedVerilogModuleWidthModel {
    const core::SourceFile* source{nullptr};
    const std::vector<parser::HdlToken>* tokens{nullptr};
    std::size_t begin{0}, end{0};
    std::map<std::string, std::optional<std::size_t>> signalWidths;
    std::map<std::string, std::optional<std::size_t>> portWidths;
};

std::optional<std::size_t> fixedDecimalToken(const parser::HdlToken& token) {
    if (token.kind != parser::HdlTokenKind::Number) return std::nullopt;
    std::string literal;
    for (const char ch : token.text)
        if (ch != '_') literal.push_back(static_cast<char>(std::tolower(
            static_cast<unsigned char>(ch))));
    int base = 10;
    std::string_view digits = literal;
    const auto quote = literal.find('\'');
    if (quote != std::string::npos) {
        auto baseAt = quote + 1;
        if (baseAt < literal.size() && literal[baseAt] == 's') ++baseAt;
        if (baseAt >= literal.size()) return std::nullopt;
        if (literal[baseAt] == 'b') base = 2;
        else if (literal[baseAt] == 'o') base = 8;
        else if (literal[baseAt] == 'd') base = 10;
        else if (literal[baseAt] == 'h') base = 16;
        else return std::nullopt;
        digits = std::string_view(literal).substr(baseAt + 1);
    }
    if (digits.empty() || digits.find_first_of("xz?") != std::string_view::npos)
        return std::nullopt;
    unsigned long long decoded = 0;
    const auto [end, error] = std::from_chars(
        digits.data(), digits.data() + digits.size(), decoded, base);
    return error == std::errc{} && end == digits.data() + digits.size() &&
           decoded <= 65535 ? std::optional<std::size_t>{decoded} : std::nullopt;
}

std::optional<std::size_t> fixedPackedWidth(
    const std::vector<parser::HdlToken>& tokens, std::size_t begin, std::size_t end,
    const std::map<std::string, std::size_t>* parameters = nullptr) {
    const auto atom = [&](std::size_t at) -> std::optional<std::size_t> {
        if (const auto decimal = fixedDecimalToken(tokens[at])) return decimal;
        if (parameters && tokens[at].kind == parser::HdlTokenKind::Identifier) {
            const auto found = parameters->find(tokens[at].text);
            if (found != parameters->end()) return found->second;
        }
        return std::nullopt;
    };
    const auto endpoint = [&](auto&& self, std::size_t first, std::size_t last) -> std::optional<std::int64_t> {
        while (last > first + 1 && tokens[first].text == "(" && tokens[last - 1].text == ")") {
            int depth = 0;
            bool wrapsAll = true;
            for (auto k = first; k < last; ++k) {
                if (tokens[k].text == "(") ++depth;
                else if (tokens[k].text == ")") --depth;
                if (depth == 0 && k + 1 != last) { wrapsAll = false; break; }
                if (depth < 0) return std::nullopt;
            }
            if (!wrapsAll || depth != 0) break;
            ++first;
            --last;
        }
        if (first >= last) return std::nullopt;
        if (last == first + 1) return atom(first);
        // A negative logical bound still has a positive packed width.
        // Admit simple decimal unary minus without guessing sized-literal signs.
        if(last==first+2&&tokens[first].text=="-"&&
           tokens[first+1].text.find_first_not_of("0123456789_")==std::string::npos) {
            if(const auto value=fixedDecimalToken(tokens[first+1]))return -static_cast<std::int64_t>(*value);
        }
        // Binary +/- on constant/parameter expressions (e.g. [8-1:0] from `define STATE_W 8,
        // [(8)-1:0], or [LOCAL_W-1:0]) does not require overridable module parameters.
        int depth = 0;
        std::optional<std::size_t> opPos;
        for (auto k = first; k < last; ++k) {
            if (tokens[k].text == "(") ++depth;
            else if (tokens[k].text == ")") --depth;
            else if (depth == 0 && k > first && k + 1 < last &&
                     (tokens[k].text == "+" || tokens[k].text == "-")) {
                opPos = k;
            }
        }
        if (!opPos) return std::nullopt;
        const auto left = self(self, first, *opPos);
        const auto right = self(self, *opPos + 1, last);
        if (!left || !right) return std::nullopt;
        if (tokens[*opPos].text == "+" && *left <= 65535 - *right)
            return *left + *right;
        if (tokens[*opPos].text == "-" && *left >= *right)
            return *left - *right;
        return std::nullopt;
    };
    std::optional<std::size_t> width = 1;
    bool sawPackedRange = false;
    for (auto i = begin; i < end; ++i) {
        if (tokens[i].text != "[") continue;
        if (sawPackedRange) return std::nullopt;
        auto colon = i + 1;
        while (colon < end && tokens[colon].text != ":" && tokens[colon].text != "]") ++colon;
        if (colon >= end || tokens[colon].text != ":") return std::nullopt;
        auto close = colon + 1;
        while (close < end && tokens[close].text != "]") ++close;
        if (close >= end) return std::nullopt;
        const auto left = endpoint(endpoint, i + 1, colon);
        const auto right = endpoint(endpoint, colon + 1, close);
        if (!left || !right) return std::nullopt;
        width = *left > *right ? *left - *right + 1 : *right - *left + 1;
        sawPackedRange = true;
        i = close;
    }
    return width;
}

std::optional<std::size_t> tokenAtLocation(
    const std::vector<parser::HdlToken>& tokens, const core::SourceLocation& location) {
    const auto it = std::lower_bound(tokens.begin(), tokens.end(),
        std::pair{location.line, location.column},
        [](const parser::HdlToken& tok, const std::pair<std::size_t, std::size_t>& key) {
            return std::pair{tok.line, tok.column} < key;
        });
    if (it != tokens.end() && it->line == location.line && it->column == location.column) {
        return static_cast<std::size_t>(it - tokens.begin());
    }
    return std::nullopt;
}

bool nativeVhdlSignalHasAnyUse(std::span<const core::SourceFile> sources,
                               const Violation& violation) {
    if (!violation.signal) return false;
    for (const auto& source : sources) {
        if (source.language() != core::HdlLanguage::Vhdl ||
            source.path().lexically_normal() != violation.file.lexically_normal()) continue;
        const auto tokensPtr = standardTokensView(source);
        const auto& tokens = *tokensPtr;
        const auto declaration = std::ranges::find_if(tokens, [&](const auto& token) {
            return token.line == violation.line && token.column == violation.column;
        });
        if (declaration == tokens.end()) return false;
        const auto declarationIndex = static_cast<std::size_t>(declaration - tokens.begin());
        std::size_t first = 0;
        for (std::size_t i = declarationIndex; i > 0; --i) {
            if (lower(tokens[i - 1].text) == "architecture" &&
                (i < 2 || lower(tokens[i - 2].text) != "end")) {
                first = i - 1;
                break;
            }
        }
        auto last = tokens.size();
        for (std::size_t i = declarationIndex + 1; i < tokens.size(); ++i) {
            if (lower(tokens[i].text) == "architecture" &&
                (i == 0 || lower(tokens[i - 1].text) != "end")) {
                last = i;
                break;
            }
        }
        const auto name = lower(*violation.signal);
        for (auto i = first; i < last; ++i) {
            if (i != declarationIndex &&
                tokens[i].kind == parser::HdlTokenKind::Identifier &&
                lower(tokens[i].text) == name) return true;
        }
        return false;
    }
    return false;
}

std::optional<FixedVerilogModuleWidthModel> fixedVerilogModuleWidthModel(
    const parser::DesignUnitInfo& unit, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens, bool allowParameterDefaults = false) {
    if (unit.kind != parser::DesignUnitKind::VerilogModule ||
        unit.location.file.lexically_normal() != source.path().lexically_normal()) return std::nullopt;
    const auto name = tokenAtLocation(tokens, unit.location);
    if (!name || *name == 0 || tokens[*name - 1].text != "module" ||
        tokens[*name].text != unit.name) return std::nullopt;
    const auto begin = *name - 1;
    auto end = *name + 1;
    while (end < tokens.size() && tokens[end].text != "endmodule") ++end;
    if (end == tokens.size()) return std::nullopt;
    FixedVerilogModuleWidthModel model{&source, &tokens, begin, end, {}, {}};
    std::map<std::string, std::size_t> parameterDefaults;
    if (allowParameterDefaults) {
        for (const auto& parameter : unit.parameters) {
            const auto at = tokenAtLocation(tokens, parameter.location);
            if (!at || *at + 2 >= end || tokens[*at + 1].text != "=") continue;
            const auto value = fixedDecimalToken(tokens[*at + 2]);
            if (value && *value > 0 && (*at + 3 == end ||
                tokens[*at + 3].text == "," || tokens[*at + 3].text == ")"))
                parameterDefaults[parameter.name] = *value;
        }
    }
    // localparam declarations cannot be overridden by module instantiation, so
    // literal integer localparams are always fixed compile-time widths.
    for (auto i = begin + 2; i + 3 < end; ++i) {
        if (tokens[i].text != "localparam") continue;
        auto finish = i + 1;
        while (finish < end && tokens[finish].text != ";") ++finish;
        for (auto eq = i + 2; eq + 1 < finish; ++eq) {
            if (tokens[eq].text != "=" ||
                tokens[eq - 1].kind != parser::HdlTokenKind::Identifier) continue;
            const auto value = fixedDecimalToken(tokens[eq + 1]);
            if (value && *value > 0 && (eq + 2 == finish || tokens[eq + 2].text == ",")) {
                parameterDefaults[tokens[eq - 1].text] = *value;
            }
        }
        i = finish;
    }
    const auto declaredWidth = [&](std::size_t at) -> std::optional<std::size_t> {
        int parenDepth = 0;
        for (auto cursor = at; cursor > begin + 1;) {
            --cursor;
            const auto& word = tokens[cursor].text;
            if (word == ")") { ++parenDepth; continue; }
            if (word == "(") {
                if (parenDepth > 0) { --parenDepth; continue; }
                break; // Do not cross the module port-list '(' into #(parameter ...)
            }
            if (parenDepth > 0) continue;
            if (word == ";") break;
            if (word != "input" && word != "output" && word != "inout" &&
                word != "wire" && word != "reg" && word != "logic" && word != "tri") continue;
            // A name in an initializer is not a declaration name.
            for (auto between = cursor + 1; between < at; ++between)
                if (tokens[between].text == "=") return std::nullopt;
            return fixedPackedWidth(tokens, cursor + 1, at,
                                    parameterDefaults.empty() ? nullptr : &parameterDefaults);
        }
        return std::nullopt;
    };
    for (const auto& port : unit.ports) {
        const auto at = tokenAtLocation(tokens, port.location);
        if (!at || *at <= begin || *at >= end || tokens[*at].text != port.name) continue;
        auto width = declaredWidth(*at);
        if (*at + 1 < end && tokens[*at + 1].text == "[") width = std::nullopt;
        model.portWidths[port.name] = width;
        model.signalWidths[port.name] = width;
    }
    for (const auto& duplicate : unit.duplicatePortDeclarations) {
        model.portWidths[duplicate.name] = std::nullopt;
        model.signalWidths[duplicate.name] = std::nullopt;
    }
    const auto startsDeclaration = [&](std::size_t idx) -> bool {
        if (idx <= begin + 2) return true;
        auto prev = idx - 1;
        // Skip one or more preceding Verilog attributes: (* key = "val" *)
        while (prev >= begin + 3 && tokens[prev].text == ")" && tokens[prev - 1].text == "*") {
            auto open = prev - 1;
            while (open > begin + 1 && !(tokens[open - 1].text == "(" && tokens[open].text == "*")) --open;
            if (open <= begin + 1) return false;
            if (open == begin + 2) return true;
            prev = open - 2;
        }
        const auto& t = tokens[prev].text;
        if (t == ";" || t == "end" || t == "endcase" || t == "endgenerate" ||
            t == "endfunction" || t == "endtask") {
            return true;
        }
        // Named block end label: `end : block_name`
        if (prev >= begin + 4 && tokens[prev - 1].text == ":" &&
            (tokens[prev - 2].text == "end" || tokens[prev - 2].text == "endgenerate" ||
             tokens[prev - 2].text == "endfunction" || tokens[prev - 2].text == "endtask")) {
            return true;
        }
        return false;
    };
    bool inSubprogram = false;
    for (auto i = begin + 2; i < end; ++i) {
        if (tokens[i].text == "function" || tokens[i].text == "task") inSubprogram = true;
        if (tokens[i].text == "endfunction" || tokens[i].text == "endtask") inSubprogram = false;
        if (inSubprogram || (tokens[i].text != "wire" && tokens[i].text != "reg" &&
                            tokens[i].text != "logic" && tokens[i].text != "tri")) continue;
        if (!startsDeclaration(i)) continue;
        auto finish = i + 1;
        while (finish < end && tokens[finish].text != ";") ++finish;
        if (finish == end) continue;
        for (auto nameAt = i + 1; nameAt < finish; ++nameAt) {
            if (tokens[nameAt].kind != parser::HdlTokenKind::Identifier ||
                tokens[nameAt].text == "signed" || tokens[nameAt].text == "unsigned") continue;
            const auto name = tokens[nameAt].text;
            const auto next = nameAt + 1;
            if (next < finish && tokens[next].text != "," && tokens[next].text != "=" &&
                tokens[next].text != "[") continue;
            auto width = declaredWidth(nameAt);
            if (next < finish && tokens[next].text == "[") width = std::nullopt;
            if (!model.signalWidths.contains(name)) {
                model.signalWidths.emplace(name, width);
            } else if (model.portWidths.contains(name) && width &&
                       (!model.signalWidths[name] || *model.signalWidths[name] == 1 ||
                        *model.signalWidths[name] == *width)) {
                // Verilog-1995 non-ANSI port re-declaration: output q; reg [7:0] q;
                model.signalWidths[name] = width;
                model.portWidths[name] = width;
            } else {
                model.signalWidths[name] = std::nullopt;
            }
            if (next < finish && tokens[next].text == "=") {
                // C-CL05: Track balanced (), [], {} when skipping a net/reg initializer so
                // commas inside concatenations like `{1'b0, exception_i[3:0]}` are never
                // mistaken for a new variable declaration in the same statement.
                int initParens = 0, initBrackets = 0, initBraces = 0;
                for (nameAt = next + 1; nameAt < finish; ++nameAt) {
                    const auto& tok = tokens[nameAt].text;
                    if (tok == "(") ++initParens;
                    else if (tok == ")" && initParens > 0) --initParens;
                    else if (tok == "[") ++initBrackets;
                    else if (tok == "]" && initBrackets > 0) --initBrackets;
                    else if (tok == "{") ++initBraces;
                    else if (tok == "}" && initBraces > 0) --initBraces;
                    else if (tok == "," && initParens == 0 && initBrackets == 0 && initBraces == 0) break;
                }
            }
        }
        i = finish;
    }
    return model;
}

std::map<std::string, std::size_t> nativeResetSignalWidths(
    const parser::DesignUnitInfo& unit, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens) {
    std::map<std::string, std::size_t> widths;
    if (const auto model = fixedVerilogModuleWidthModel(unit, source, tokens)) {
        for (const auto& [name, width] : model->signalWidths)
            if (width && *width > 0) widths.emplace(name, *width);
    }
    return widths;
}

std::map<std::string,std::pair<std::int64_t,std::int64_t>> nativeTristateSignalRanges(
    const parser::DesignUnitInfo& unit,const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens,bool allowParameterDefaults,
    std::set<std::string>* signedSignals,std::set<std::string>* unsupportedSignals) {
    std::map<std::string,std::pair<std::int64_t,std::int64_t>> result;
    const auto model=fixedVerilogModuleWidthModel(unit,source,tokens,allowParameterDefaults);
    if(!model)return result;
    const VerilogConstantExpressions symbols(tokens);
    detail::NativeVerilogInteger fold(tokens,symbols);
    std::map<std::string,std::size_t> defaults;
    if(allowParameterDefaults)for(const auto& parameter:unit.parameters) {
        const auto at=tokenAtLocation(tokens,parameter.location);
        // Preserve type/override uncertainty. Only a complete, untyped,
        // directly declared numeric default enters this range adapter.
        if(!at||*at==0||*at+3>=model->end||tokens[*at-1].text!="parameter"||tokens[*at+1].text!="=")continue;
        const auto value=fixedDecimalToken(tokens[*at+2]);
        if(value&&(tokens[*at+3].text==","||tokens[*at+3].text==")"))defaults[parameter.name]=*value;
    }
    const auto endpoint=[&](std::size_t first,std::size_t last)->std::optional<std::int64_t> {
        bool names=false;for(auto i=first;i<last;++i)names|=tokens[i].kind==parser::HdlTokenKind::Identifier;
        if(!names) {
            const auto value=fold.evaluate(first,last);
            if(!value||value->width==0||value->width>64)return {};
            if(value->negative()) {
                const auto bits=value->width==64?value->bits:value->bits|(~std::uint64_t{0}<<value->width);
                const auto signedValue=std::bit_cast<std::int64_t>(bits);
                return signedValue>=-65535?std::optional<std::int64_t>{signedValue}:std::nullopt;
            }
            return value->bits<=65535?std::optional<std::int64_t>{static_cast<std::int64_t>(value->bits)}:std::nullopt;
        }
        const auto atom=[&](std::size_t at)->std::optional<std::size_t> {
            if(const auto value=fixedDecimalToken(tokens[at]))return value;
            const auto found=defaults.find(tokens[at].text);
            return found==defaults.end()?std::nullopt:std::optional<std::size_t>{found->second};
        };
        if(last==first+1)return atom(first);
        if(last!=first+3)return {};
        const auto left=atom(first),right=atom(first+2);
        if(!left||!right)return {};
        if(tokens[first+1].text=="+"&&*left<=65535-*right)return *left+*right;
        if(tokens[first+1].text=="-"&&*left>=*right)return *left-*right;
        return {};
    };
    for(const auto& declaration:VerilogNamingDeclarations(source,tokens).collect()) {
        if(declaration.subject!=VerilogNamingSubject::WireLike||declaration.moduleName!=unit.name||
           declaration.tokenIndex<=model->begin||declaration.tokenIndex>=model->end)continue;
        const auto at=declaration.tokenIndex;
        // A post-name dimension is unpacked; its word selection is not a
        // packed bit. This source adapter has no complete array lowering.
        if(at+1<model->end&&tokens[at+1].text=="[") {
            if(unsupportedSignals)unsupportedSignals->insert(declaration.normalizedName);
            continue;
        }
        const auto found=model->signalWidths.find(declaration.normalizedName);
        if(found==model->signalWidths.end()||!found->second)continue;
        auto first=at;
        while(first>model->begin+1) {
            --first;
            const auto& word=tokens[first].text;
            if(word==";"||word=="=")break;
            if(word=="input"||word=="output"||word=="inout"||word=="wire"||word=="reg"||word=="logic"||word=="tri")break;
        }
        std::optional<std::pair<std::int64_t,std::int64_t>> range=std::pair<std::int64_t,std::int64_t>{0,0};
        for(auto i=first+1;i<at;++i)if(tokens[i].text=="[") {
            auto colon=i+1;while(colon<at&&tokens[colon].text!=":"&&tokens[colon].text!="]")++colon;
            auto close=colon;while(close<at&&tokens[close].text!="]")++close;
            if(colon>=at||close>=at||tokens[colon].text!=":"){range.reset();break;}
            const auto left=endpoint(i+1,colon),right=endpoint(colon+1,close);
            if(!left||!right){range.reset();break;}
            range=std::pair{static_cast<std::int64_t>(*left),static_cast<std::int64_t>(*right)};
            i=close;
        }
        if(range) {
            const auto width=range->first>=range->second?range->first-range->second+1:range->second-range->first+1;
            if(static_cast<std::uint64_t>(width)==*found->second) {
                result[declaration.normalizedName]=*range;
                if(signedSignals) {
                    bool sign=false;
                    for(auto i=first;i<at;++i) {
                        if(tokens[i].text=="signed")sign=true;
                        if(tokens[i].text=="unsigned")sign=false;
                    }
                    if(sign)signedSignals->insert(declaration.normalizedName);
                    else signedSignals->erase(declaration.normalizedName);
                }
            }
        }
    }
    return result;
}

std::optional<std::size_t> fixedBoundedExpressionWidth(
    const FixedVerilogModuleWidthModel& model, std::size_t begin, std::size_t end,
    bool multiplicationSum);

std::optional<std::size_t> fixedConnectionActualWidth(
    const FixedVerilogModuleWidthModel& parent, const core::SourceLocation& actual) {
    const auto& tokens = *parent.tokens;
    const auto at = tokenAtLocation(tokens, actual);
    if (!at || *at <= parent.begin || *at >= parent.end) return std::nullopt;
    int parens = 0, brackets = 0, braces = 0;
    auto end = *at;
    for (; end < parent.end; ++end) {
        const auto& text = tokens[end].text;
        if (text == "(") ++parens;
        else if (text == "[") ++brackets;
        else if (text == "{") ++braces;
        else if (text == ")") {
            if (parens == 0 && brackets == 0 && braces == 0) break;
            --parens;
        } else if (text == "]") --brackets;
        else if (text == "}") --braces;
        else if (text == "," && parens == 0 && brackets == 0 && braces == 0) break;
        if (parens < 0 || brackets < 0 || braces < 0) return std::nullopt;
    }
    if (end <= *at || end > parent.end || parens != 0 ||
        brackets != 0 || braces != 0) return std::nullopt;
    return fixedBoundedExpressionWidth(parent, *at, end, false);
}

std::optional<std::size_t> fixedSimpleConditionWidth(
    const FixedVerilogModuleWidthModel& model, std::size_t begin, std::size_t end) {
    const auto& tokens = *model.tokens;
    if (begin >= end || end > model.end) return std::nullopt;
    if (end == begin + 1 && tokens[begin].kind == parser::HdlTokenKind::Number) {
        const auto& literal = tokens[begin].text;
        const auto quote = literal.find('\'');
        if (quote == std::string::npos) return std::nullopt;
        std::size_t width = 0;
        const auto [last, error] = std::from_chars(literal.data(), literal.data() + quote, width);
        return error == std::errc{} && last == literal.data() + quote &&
               width > 0 && width <= 65536 ? std::optional<std::size_t>{width} : std::nullopt;
    }
    if (tokens[begin].kind != parser::HdlTokenKind::Identifier) return std::nullopt;
    const auto found = model.signalWidths.find(tokens[begin].text);
    if (found == model.signalWidths.end() || !found->second) return std::nullopt;
    if (end == begin + 1) return found->second;
    if (tokens[begin + 1].text != "[" || tokens[end - 1].text != "]") return std::nullopt;
    if (end == begin + 4 && fixedDecimalToken(tokens[begin + 2])) return 1;
    if (end == begin + 6 && tokens[begin + 3].text == ":") {
        const auto left = fixedDecimalToken(tokens[begin + 2]);
        const auto right = fixedDecimalToken(tokens[begin + 4]);
        if (left && right)
            return *left > *right ? *left - *right + 1 : *right - *left + 1;
    }
    return std::nullopt;
}

bool fixedVerilogLiteralEqualsTwo(const std::vector<parser::HdlToken>& tokens,
                                  std::size_t begin, std::size_t end) {
    while (end > begin + 1 && tokens[begin].text == "(" &&
           tokens[end - 1].text == ")") {
        int depth = 0;
        bool complete = true;
        for (auto at = begin; at < end; ++at) {
            if (tokens[at].text == "(") ++depth;
            else if (tokens[at].text == ")") --depth;
            if (depth == 0 && at + 1 != end) { complete = false; break; }
            if (depth < 0) return false;
        }
        if (!complete || depth != 0) break;
        ++begin;
        --end;
    }
    if (end != begin + 1 ||
        tokens[begin].kind != parser::HdlTokenKind::Number) return false;
    std::string literal;
    for (const char ch : tokens[begin].text)
        if (ch != '_') literal.push_back(static_cast<char>(std::tolower(
            static_cast<unsigned char>(ch))));
    const auto quote = literal.find('\'');
    int base = 10;
    std::string_view digits = literal;
    if (quote != std::string::npos) {
        auto baseAt = quote + 1;
        if (baseAt < literal.size() && literal[baseAt] == 's') ++baseAt;
        if (baseAt >= literal.size()) return false;
        if (literal[baseAt] == 'b') base = 2;
        else if (literal[baseAt] == 'o') base = 8;
        else if (literal[baseAt] == 'd') base = 10;
        else if (literal[baseAt] == 'h') base = 16;
        else return false;
        digits = std::string_view(literal).substr(baseAt + 1);
    }
    if (digits.empty() || digits.find_first_of("xz?") != std::string_view::npos)
        return false;
    unsigned long long value = 0;
    const auto [last, error] = std::from_chars(
        digits.data(), digits.data() + digits.size(), value, base);
    return error == std::errc{} && last == digits.data() + digits.size() && value == 2;
}

std::optional<std::size_t> fixedBoundedExpressionWidth(
    const FixedVerilogModuleWidthModel& model, std::size_t begin, std::size_t end,
    bool multiplicationSum) {
    const auto& tokens = *model.tokens;
    if (begin >= end || end > model.end) return std::nullopt;

    // Strip only a pair of parentheses that encloses the complete expression.
    while (end > begin + 1 && tokens[begin].text == "(" && tokens[end - 1].text == ")") {
        int depth = 0;
        bool enclosesAll = true;
        for (auto i = begin; i < end; ++i) {
            if (tokens[i].text == "(") ++depth;
            else if (tokens[i].text == ")") --depth;
            if (depth == 0 && i + 1 != end) { enclosesAll = false; break; }
            if (depth < 0) return std::nullopt;
        }
        if (!enclosesAll || depth != 0) break;
        ++begin;
        --end;
    }
    if (begin >= end) return std::nullopt;

    if (detail::VerilogConditionExpression(tokens, begin, end,
            [](auto, auto)->std::optional<std::size_t>{ return std::nullopt; },
            [](auto, auto)->std::optional<std::size_t>{ return std::nullopt; })
            .scalarResult()) return 1;

    // Preserve Verilog precedence when mixing scalar Boolean results with
    // vectors. Native 0x29..0x2d/0x34..0x3b/0x45..0x47 are unsigned, width
    // max(requested,1); the public wrapper starts requested at -1.
    std::optional<std::size_t> lowRoot;
    int lowPriority = 100;
    int lowParens = 0, lowBrackets = 0, lowBraces = 0;
    for (auto at = begin; at < end; ++at) {
        const auto& text = tokens[at].text;
        if (text == "(") ++lowParens;
        else if (text == ")") --lowParens;
        else if (text == "[") ++lowBrackets;
        else if (text == "]") --lowBrackets;
        else if (text == "{") ++lowBraces;
        else if (text == "}") --lowBraces;
        else if (lowParens == 0 && lowBrackets == 0 && lowBraces == 0) {
            if (text == "?" || text == ":") return std::nullopt;
            if (at == begin || at + 1 == end) continue;
            const auto& previous = tokens[at - 1];
            const bool afterOperand = previous.kind == parser::HdlTokenKind::Identifier ||
                previous.kind == parser::HdlTokenKind::Number || previous.text == ")" ||
                previous.text == "]" || previous.text == "}";
            if (!afterOperand) continue; // &/|/^ may instead be prefix reductions.
            const int priority = text == "||" ? 1 : text == "&&" ? 2 : text == "|" ? 3 :
                (text == "^" || text == "^~" || text == "~^") ? 4 : text == "&" ? 5 :
                (text == "==" || text == "!=" || text == "===" || text == "!==") ? 6 :
                (text == "<" || text == "<=" || text == ">=" || text == ">") ? 7 : 100;
            if (priority < 100 && priority <= lowPriority) { lowRoot = at; lowPriority = priority; }
        }
        if (lowParens < 0 || lowBrackets < 0 || lowBraces < 0) return std::nullopt;
    }
    if (lowParens || lowBrackets || lowBraces) return std::nullopt;
    if (lowRoot) {
        // Valid scalar roots returned above; a rejected scalar syntax tree
        // must not be re-admitted by the older width-only fallback.
        if (lowPriority <= 2 || lowPriority >= 6) return std::nullopt;
        const auto left = fixedBoundedExpressionWidth(model, begin, *lowRoot, multiplicationSum);
        const auto right = fixedBoundedExpressionWidth(model, *lowRoot + 1, end, multiplicationSum);
        if (!left || !right) return std::nullopt;
        return std::max(*left, *right);
    }

    // A bounded concatenation has the sum of its directly resolvable items.
    if (tokens[begin].text == "{" && tokens[end - 1].text == "}") {
        if (begin + 4 < end &&
            tokens[begin + 1].kind == parser::HdlTokenKind::Number &&
            tokens[begin + 2].text == "{" && tokens[end - 2].text == "}") {
            int depth = 0;
            bool closesAtEnd = false;
            for (auto i = begin + 2; i < end - 1; ++i) {
                if (tokens[i].text == "{") ++depth;
                else if (tokens[i].text == "}" && --depth == 0) {
                    closesAtEnd = i == end - 2;
                    break;
                }
                if (depth < 0) return std::nullopt;
            }
            const auto count = fixedDecimalToken(tokens[begin + 1]);
            // AST_REPLICATE forces the helper flag back to zero for its
            // repeated child even when its caller selected flag one.
            const auto width = closesAtEnd
                ? fixedBoundedExpressionWidth(model, begin + 3, end - 2, false)
                : std::nullopt;
            if (!count || !width || *count == 0 ||
                *count > 65536 / *width) return std::nullopt;
            return *count * *width;
        }
        std::size_t total = 0;
        std::size_t item = begin + 1;
        int parens = 0;
        int braces = 0;
        for (auto i = item; i < end - 1; ++i) {
            if (tokens[i].text == "(") ++parens;
            else if (tokens[i].text == ")") --parens;
            else if (tokens[i].text == "{") ++braces;
            else if (tokens[i].text == "}") --braces;
            if (parens < 0 || braces < 0) return std::nullopt;
            if (tokens[i].text != "," || parens != 0 || braces != 0) continue;
            const auto width = fixedBoundedExpressionWidth(
                model, item, i, multiplicationSum);
            if (!width || total > 65536 - *width) return std::nullopt;
            total += *width;
            item = i + 1;
        }
        const auto width = fixedBoundedExpressionWidth(
            model, item, end - 1, multiplicationSum);
        if (!width || total > 65536 - *width) return std::nullopt;
        total += *width;
        return total == 0 ? std::nullopt : std::optional<std::size_t>{total};
    }

    int parens = 0, braces = 0, brackets = 0;

    // The recovered fifth helper argument is zero. In this mode nested
    // ADD/SUB/MUL/DIV/MOD take max(child widths), while POW propagates the
    // first child. Split the lowest-precedence top-level arithmetic root.
    struct ArithmeticRoot {
        std::size_t token;
        std::size_t tokenCount;
        bool power;
        bool multiplication;
    };
    const auto binarySign = [&](std::size_t token) {
        if (token == begin) return false;
        const auto& previous = tokens[token - 1].text;
        return previous != "+" && previous != "-" && previous != "*" &&
            previous != "/" && previous != "%" && previous != "(" &&
            previous != "{" && previous != "," && previous != "?" &&
            previous != ":";
    };
    std::optional<ArithmeticRoot> additive;
    std::optional<ArithmeticRoot> multiplicative;
    std::optional<ArithmeticRoot> power;
    parens = braces = brackets = 0;
    for (auto i = begin; i < end; ++i) {
        const auto& text = tokens[i].text;
        if (text == "(") ++parens;
        else if (text == ")") --parens;
        else if (text == "{") ++braces;
        else if (text == "}") --braces;
        else if (text == "[") ++brackets;
        else if (text == "]") --brackets;
        else if (parens == 0 && braces == 0 && brackets == 0) {
            if ((text == "+" || text == "-") && binarySign(i)) {
                additive = ArithmeticRoot{i, 1, false, false};
            } else if (text == "/" || text == "%") {
                multiplicative = ArithmeticRoot{i, 1, false, false};
            } else if (text == "**") {
                if (!power) power = ArithmeticRoot{i, 1, true, false};
            } else if (text == "*") {
                const bool previousStar = i > begin && tokens[i - 1].text == "*";
                const bool nextStar = i + 1 < end && tokens[i + 1].text == "*";
                if (!previousStar && !nextStar)
                    multiplicative = ArithmeticRoot{i, 1, false, true};
                else if (nextStar && !power)
                    power = ArithmeticRoot{i, 2, true, false};
            }
        }
    }
    const auto root = additive ? additive : (multiplicative ? multiplicative : power);
    if (root && root->token > begin && root->token + root->tokenCount < end) {
        const auto left = fixedBoundedExpressionWidth(
            model, begin, root->token, multiplicationSum);
        const auto right = fixedBoundedExpressionWidth(
            model, root->token + root->tokenCount, end, multiplicationSum);
        if (!left || !right) return std::nullopt;
        if (root->power) return left;
        if (root->multiplication && multiplicationSum) {
            // In the recovered flag-one AST_MUL branch, the first direct
            // constant child whose decoded value is exactly two contributes
            // one bit; all other direct children contribute their inferred
            // widths. Preserve that unusual vendor special case.
            auto leftContribution = *left;
            auto rightContribution = *right;
            const bool leftTwo = fixedVerilogLiteralEqualsTwo(
                tokens, begin, root->token);
            if (leftTwo) leftContribution = 1;
            else if (fixedVerilogLiteralEqualsTwo(
                         tokens, root->token + root->tokenCount, end))
                rightContribution = 1;
            if (leftContribution > 65536 - rightContribution) return std::nullopt;
            return leftContribution + rightContribution;
        }
        return std::max(*left, *right);
    }
    // Unary operators bind tighter than binary arithmetic. Only apply them
    // after locating the complete binary root, so !A + B keeps B's width.
    if (tokens[begin].text == "~" || tokens[begin].text == "+" || tokens[begin].text == "-")
        return fixedBoundedExpressionWidth(model, begin + 1, end, multiplicationSum);
    if (tokens[begin].text == "!" || tokens[begin].text == "&" || tokens[begin].text == "|" ||
        tokens[begin].text == "^" || tokens[begin].text == "~&" || tokens[begin].text == "~|" ||
        tokens[begin].text == "~^" || tokens[begin].text == "^~") {
        // A valid scalar root was already admitted above. Do not treat a
        // leading unary operator as the root of an unsupported shift/call.
        return std::nullopt;
    }
    return fixedSimpleConditionWidth(model, begin, end);
}

std::optional<std::size_t> fixedBoundedLogicalOperandWidth(
    const FixedVerilogModuleWidthModel& model, std::size_t begin, std::size_t end) {
    return fixedBoundedExpressionWidth(model, begin, end, false);
}

void checkNativeVerilogVectorLogical(AnalysisResult& result,
                                     std::span<const core::SourceFile> sources,
                                     const AnalysisOptions& options,
    const FrontendInputMap& frontendInputs) {
    (void)options;
    std::optional<ExpandedWidthProject> widthProjectFallback;
    const auto& project = cachedExpandedWidthProject(sources, frontendInputs, widthProjectFallback);
    forExpandedRuleRoots(result,sources,frontendInputs,[&](const ExpandedRuleInput& input) {
        const auto& source=input.source;
        const auto tokensPtr = standardTokensView(source);
        const auto& tokens = *tokensPtr;
        const auto units = parser::parseDesignUnits(source);
        for (const auto& unit : units) {
            if (unit.kind != parser::DesignUnitKind::VerilogModule) continue;
            const auto model = fixedVerilogModuleWidthModel(
                unit, source, tokens, project.allowDefaults(unit.name));
            if (!model) continue;
            std::size_t body = model->begin + 2;
            int parentheses = 0;
            for (; body < model->end; ++body) {
                if (tokens[body].text == "(") ++parentheses;
                else if (tokens[body].text == ")") --parentheses;
                else if (tokens[body].text == ";" && parentheses == 0) { ++body; break; }
            }
            if (body >= model->end) continue;
            // C-CR05: Distinguish procedural nonblocking assignment `<=` from relational `<=`
            // so `logicalIsland` includes full relational/equality subexpressions (e.g. `a || b != 4'b0`)
            // without crossing procedural assignment boundaries (e.g. `OUT1 <= IN1 && IN2`).
            std::set<std::size_t> nonblockingAssignments;
            {
                std::vector<std::size_t> processes;
                for (auto at = model->begin; at < model->end; ++at) {
                    const auto& word = tokens[at].text;
                    if (word == "always" || word == "always_ff" || word == "always_comb" ||
                        word == "always_latch" || word == "initial") {
                        processes.push_back(at);
                    }
                }
                for (std::size_t p = 0; p < processes.size(); ++p) {
                    auto pBegin = processes[p] + 1;
                    const auto pEnd = p + 1 < processes.size() ? processes[p + 1] : model->end;
                    if (pBegin < pEnd && tokens[pBegin].text == "@") {
                        ++pBegin;
                        if (pBegin < pEnd && tokens[pBegin].text == "(") {
                            const auto close = closeParen(tokens, pBegin);
                            if (close >= pEnd) continue;
                            pBegin = close + 1;
                        } else if (pBegin < pEnd) {
                            ++pBegin;
                        }
                    }
                    const auto assignments = detail::DefaultAssignmentScanner(
                        tokens, pBegin, pEnd, [](const auto&) { return false; }).scan();
                    for (const auto& assignment : assignments.assignments) {
                        if (tokens[assignment.assignmentOperator].text == "<=") {
                            nonblockingAssignments.insert(assignment.assignmentOperator);
                        }
                    }
                }
            }
            const auto isComparisonOperator = [&](std::size_t at) {
                const auto& text = tokens[at].text;
                if (text == "<=") return !nonblockingAssignments.contains(at);
                return text == "==" || text == "!=" || text == "===" || text == "!==" ||
                    text == "==?" || text == "!=?" ||
                    text == "<" || text == ">" || text == ">=";
            };
            const auto allowedExpressionToken = [&](std::size_t at) {
                const auto& text = tokens[at].text;
                return tokens[at].kind == parser::HdlTokenKind::Identifier ||
                    tokens[at].kind == parser::HdlTokenKind::Number ||
                    text == "+" || text == "-" || text == "*" || text == "**" || text == "/" ||
                    text == "%" || text == "~" || text == "&" || text == "|" ||
                    text == "^" || text == "^~" || text == "~^" ||
                    text == "~&" || text == "~|" || text == "!" ||
                    text == "&&" || text == "||" || text == "(" || text == ")" ||
                    text == "[" || text == "]" || text == "{" || text == "}" ||
                    text == "<<" || text == ">>" || text == "<<<" || text == ">>>" ||
                    isComparisonOperator(at);
            };
            const auto logicalIsland = [&](std::size_t op) {
                std::size_t first = op;
                int parens = 0, brackets = 0, braces = 0;
                while (first > body) {
                    const auto candidate = first - 1;
                    const auto& text = tokens[candidate].text;
                    if (text == ")") ++parens;
                    else if (text == "]") ++brackets;
                    else if (text == "}") ++braces;
                    else if (text == "(") { if (parens == 0) break; --parens; }
                    else if (text == "[") { if (brackets == 0) break; --brackets; }
                    else if (text == "{") { if (braces == 0) break; --braces; }
                    else if (parens == 0 && brackets == 0 && braces == 0 &&
                             !allowedExpressionToken(candidate)) break;
                    first = candidate;
                }
                std::size_t last = op + 1;
                parens = brackets = braces = 0;
                while (last < model->end) {
                    const auto& text = tokens[last].text;
                    if (text == "(") ++parens;
                    else if (text == "[") ++brackets;
                    else if (text == "{") ++braces;
                    else if (text == ")") { if (parens == 0) break; --parens; }
                    else if (text == "]") { if (brackets == 0) break; --brackets; }
                    else if (text == "}") { if (braces == 0) break; --braces; }
                    else if (parens == 0 && brackets == 0 && braces == 0 &&
                             !allowedExpressionToken(last)) break;
                    ++last;
                }
                return std::pair{first, last};
            };
            std::set<std::size_t> emittedLogical;
            // IEEE 1800 / Verilog-2005 precedence-climbing expression parser and
            // self-determined bit-width evaluator for GJB10157 A-9-1 (GJB10157.8.8).
            // Precedence (lowest to highest):
            //   1: ?: (right-associative)
            //   2: || (left-associative, 1-bit logical)
            //   3: && (left-associative, 1-bit logical)
            //   4: |  (left-associative, max width)
            //   5: ^ ^~ ~^ (left-associative, max width)
            //   6: &  (left-associative, max width)
            //   7: == != === !== ==? !=? (left-associative, 1-bit)
            //   8: < <= > >= (left-associative, 1-bit; excluding procedural NBA <=)
            //   9: << >> <<< >>> (left-associative, LHS width)
            //  10: + - (left-associative, max width)
            //  11: * / % (left-associative, max width)
            //  12: ** (left-associative, LHS width)
            //  13: prefix unary ! (1-bit logical), & ~& | ~| ^ ~^ ^~ (1-bit reduction),
            //      ~ + - (preserves operand width)
            const auto combineMaxWidth = [](std::optional<std::size_t> a,
                                            std::optional<std::size_t> b)
                    -> std::optional<std::size_t> {
                if (a && b) return std::max(*a, *b);
                if (a && *a > 1) return a;
                if (b && *b > 1) return b;
                return std::nullopt;
            };
            const auto emitVectorLogical = [&](std::size_t opToken) {
                if (emittedLogical.insert(opToken).second) {
                    emit(result, "GJB10157.8.8", source,
                         tokens[opToken].line, tokens[opToken].column,
                         "逻辑运算符 " + tokens[opToken].text +
                             " 的已解析操作数是多位向量");
                }
            };
            const auto analyzeLogicalIsland = [&](std::size_t first, std::size_t last) {
                struct ParsedExpr {
                    bool valid{false};
                    std::optional<std::size_t> width;
                };
                std::size_t pos = first;
                const auto isTok = [&](std::string_view s) {
                    return pos < last && tokens[pos].text == s;
                };
                const auto takeTok = [&](std::string_view s) {
                    if (!isTok(s)) return false;
                    ++pos;
                    return true;
                };
                const auto binaryPrecedence = [&](std::size_t at) -> std::pair<int, std::size_t> {
                    if (at >= last) return {-1, 0};
                    const auto& op = tokens[at].text;
                    if (op == "?") return {1, 1};
                    if (op == "||") return {2, 1};
                    if (op == "&&") return {3, 1};
                    if (op == "|") return {4, 1};
                    if (op == "^" || op == "^~" || op == "~^") return {5, 1};
                    if (op == "&") return {6, 1};
                    if (op == "==" || op == "!=" || op == "===" || op == "!==" ||
                        op == "==?" || op == "!=?") return {7, 1};
                    if (op == "<" || op == ">" || op == ">=" ||
                        (op == "<=" && !nonblockingAssignments.contains(at))) return {8, 1};
                    if (op == "<<" || op == ">>" || op == "<<<" || op == ">>>") return {9, 1};
                    if (op == "+" || op == "-") return {10, 1};
                    if (op == "**") return {12, 1};
                    if (op == "*") {
                        if (at + 1 < last && tokens[at + 1].text == "*") return {12, 2};
                        return {11, 1};
                    }
                    if (op == "/" || op == "%") return {11, 1};
                    return {-1, 0};
                };

                std::function<ParsedExpr(int, unsigned)> parseExpr;
                std::function<ParsedExpr(unsigned)> parsePrimary;

                parsePrimary = [&](unsigned depth) -> ParsedExpr {
                    if (pos >= last || depth > 128) return {};
                    const auto start = pos;
                    const auto& op = tokens[pos].text;
                    if (op == "!" || op == "~" || op == "+" || op == "-" ||
                        op == "&" || op == "~&" || op == "|" || op == "~|" ||
                        op == "^" || op == "~^" || op == "^~") {
                        const auto opTok = pos++;
                        auto child = parseExpr(13, depth + 1);
                        if (!child.valid) return {};
                        if (op == "!") {
                            if (child.width && *child.width > 1) emitVectorLogical(opTok);
                            return {true, std::optional<std::size_t>{1}};
                        }
                        if (op == "~" || op == "+" || op == "-") {
                            return {true, child.width};
                        }
                        // Unary reduction operators (&, ~&, |, ~|, ^, ~^, ^~) produce 1-bit results.
                        return {true, std::optional<std::size_t>{1}};
                    }
                    if (takeTok("(")) {
                        auto inner = parseExpr(0, depth + 1);
                        if (!inner.valid || !takeTok(")")) return {};
                        return inner;
                    }
                    if (takeTok("{")) {
                        const auto countBegin = pos;
                        auto firstItem = parseExpr(0, depth + 1);
                        if (!firstItem.valid) return {};
                        if (isTok("{")) {
                            const auto repCount = (pos == countBegin + 1)
                                ? fixedDecimalToken(tokens[countBegin])
                                : std::nullopt;
                            auto repeated = parsePrimary(depth + 1);
                            if (!repeated.valid || !takeTok("}")) return {};
                            std::optional<std::size_t> width;
                            if (repCount && *repCount > 0 && repeated.width && *repeated.width > 0 &&
                                *repCount <= 65536 / *repeated.width) {
                                width = *repCount * *repeated.width;
                            }
                            return {true, width};
                        }
                        std::optional<std::size_t> total = firstItem.width;
                        bool anyVector = firstItem.width && *firstItem.width > 1;
                        std::size_t maxKnown = firstItem.width.value_or(0);
                        while (takeTok(",")) {
                            auto item = parseExpr(0, depth + 1);
                            if (!item.valid) return {};
                            if (item.width && *item.width > 1) {
                                anyVector = true;
                                maxKnown = std::max(maxKnown, *item.width);
                            }
                            if (total && item.width && *item.width <= 65536 &&
                                *total <= 65536 - *item.width) {
                                *total += *item.width;
                            } else {
                                total.reset();
                            }
                        }
                        if (!takeTok("}")) return {};
                        if (total) return {true, total};
                        if (anyVector) return {true, std::optional<std::size_t>{maxKnown}};
                        return {true, std::nullopt};
                    }
                    const bool isIdent = tokens[pos].kind == parser::HdlTokenKind::Identifier;
                    const bool isNum = tokens[pos].kind == parser::HdlTokenKind::Number;
                    if (!isIdent && !isNum) return {};
                    ++pos;
                    bool unsupportedPostfix = false;
                    std::size_t bracketCount = 0;
                    std::optional<std::size_t> indexedPartWidth;
                    while (isIdent && pos < last) {
                        if (takeTok("(")) {
                            unsupportedPostfix = true;
                            if (!takeTok(")")) {
                                do {
                                    if (!parseExpr(0, depth + 1).valid) return {};
                                } while (takeTok(","));
                                if (!takeTok(")")) return {};
                            }
                        } else if (takeTok("[")) {
                            ++bracketCount;
                            if (!parseExpr(0, depth + 1).valid) return {};
                            if (takeTok(":") || takeTok("+:") || takeTok("-:")) {
                                const auto sep = tokens[pos - 1].text;
                                const auto rhsStart = pos;
                                if (!parseExpr(0, depth + 1).valid) return {};
                                if ((sep == "+:" || sep == "-:") && pos == rhsStart + 1) {
                                    indexedPartWidth = fixedDecimalToken(tokens[rhsStart]);
                                }
                            }
                            if (!takeTok("]")) return {};
                        } else if (takeTok(".") || takeTok("::")) {
                            unsupportedPostfix = true;
                            if (pos >= last ||
                                tokens[pos].kind != parser::HdlTokenKind::Identifier) return {};
                            ++pos;
                        } else {
                            break;
                        }
                    }
                    if (unsupportedPostfix) return {true, std::nullopt};
                    if (auto w = fixedSimpleConditionWidth(*model, start, pos)) {
                        return {true, w};
                    }
                    if (bracketCount == 1 && indexedPartWidth && *indexedPartWidth > 0 &&
                        *indexedPartWidth <= 65536) {
                        const auto found = model->signalWidths.find(tokens[start].text);
                        if (found != model->signalWidths.end() && found->second) {
                            return {true, indexedPartWidth};
                        }
                    }
                    return {true, std::nullopt};
                };

                parseExpr = [&](int minRank, unsigned depth) -> ParsedExpr {
                    if (depth > 128) return {};
                    auto left = parsePrimary(depth + 1);
                    if (!left.valid) return {};
                    while (pos < last) {
                        const auto [rank, tokCount] = binaryPrecedence(pos);
                        if (rank < minRank) break;
                        const auto opTok = pos;
                        pos += tokCount;
                        if (rank == 1) {
                            // Ternary conditional `cond ? yes : no` (right-associative).
                            auto yes = parseExpr(0, depth + 1);
                            if (!yes.valid || !takeTok(":")) return {};
                            auto no = parseExpr(rank, depth + 1);
                            if (!no.valid) return {};
                            left.width = combineMaxWidth(yes.width, no.width);
                            continue;
                        }
                        auto right = parseExpr(rank + 1, depth + 1);
                        if (!right.valid) return {};
                        if (rank == 2 || rank == 3) {
                            // Logical OR (||) / Logical AND (&&): operand width check + 1-bit result.
                            if ((left.width && *left.width > 1) ||
                                (right.width && *right.width > 1)) {
                                emitVectorLogical(opTok);
                            }
                            left.width = 1;
                        } else if (rank == 7 || rank == 8) {
                            // Equality and relational comparisons always yield a 1-bit result.
                            left.width = 1;
                        } else if (rank == 9 || rank == 12) {
                            // Shift (<<, >>, <<<, >>>) and power (**) inherit LHS self-determined width.
                            // left.width unchanged.
                        } else {
                            // Bitwise (|, ^, ^~, ~^, &) and arithmetic (+, -, *, /, %) yield max width.
                            left.width = combineMaxWidth(left.width, right.width);
                        }
                    }
                    return left;
                };

                (void)parseExpr(0, 0);
            };
            std::set<std::pair<std::size_t, std::size_t>> analyzedLogicalIslands;
            for (auto i = body; i < model->end; ++i) {
                if (tokens[i].text != "&&" && tokens[i].text != "||" &&
                    tokens[i].text != "!") continue;
                const auto island = logicalIsland(i);
                if (analyzedLogicalIslands.insert(island).second)
                    analyzeLogicalIsland(island.first, island.second);
            }
        }
    });
}

void checkNativeVerilogConditionWidths(AnalysisResult& result,
                                        std::span<const core::SourceFile> sources,
                                        const FrontendInputMap& frontendInputs) {
    forExpandedRuleRoots(result,sources,frontendInputs,[&](const ExpandedRuleInput& input) {
        const auto& source=input.source;
        const auto tokensPtr=standardTokensView(source);
        const auto& tokens=*tokensPtr;
        for (const auto& unit : parser::parseDesignUnits(source)) {
            if (unit.kind != parser::DesignUnitKind::VerilogModule) continue;
            const auto model = fixedVerilogModuleWidthModel(unit, source, tokens);
            if (!model) continue;
            const auto conditionWidth = [&](std::size_t begin, std::size_t end) {
                return detail::VerilogConditionExpression(tokens,begin,end,
                    [&](auto first,auto last){return fixedBoundedLogicalOperandWidth(*model,first,last);},
                    [&](auto first,auto last)->std::optional<std::size_t>{
                        return last==first+1?fixedDecimalToken(tokens[first]):std::nullopt;
                    }).width();
            };
            // Establish procedural assignment operators before treating <= as
            // a ternary boundary. Relational <= inside RHS expressions stays
            // in the expression tree. Scan each process entry range once.
            std::set<std::size_t> nonblockingAssignments;
            std::vector<std::size_t> processes;
            for(auto at=model->begin;at<model->end;++at) {
                const auto& word=tokens[at].text;
                if(word=="always"||word=="always_ff"||word=="always_comb"||
                   word=="always_latch"||word=="initial")processes.push_back(at);
            }
            for(std::size_t p=0;p<processes.size();++p) {
                auto begin=processes[p]+1;
                const auto end=p+1<processes.size()?processes[p+1]:model->end;
                if(begin<end&&tokens[begin].text=="@") {
                    ++begin;
                    if(begin<end&&tokens[begin].text=="(") {
                        const auto close=closeParen(tokens,begin);
                        if(close>=end)continue;
                        begin=close+1;
                    } else if(begin<end)++begin;
                }
                const auto assignments=detail::DefaultAssignmentScanner(tokens,begin,end,
                    [](const auto&){return false;}).scan();
                for(const auto& assignment:assignments.assignments)
                    if(tokens[assignment.assignmentOperator].text=="<=")
                        nonblockingAssignments.insert(assignment.assignmentOperator);
            }
            for (auto i = model->begin + 1; i + 2 < model->end; ++i) {
                if (tokens[i].text == "if" && tokens[i + 1].text == "(") {
                    int depth = 1;
                    auto close = i + 2;
                    for (; close < model->end && depth != 0; ++close) {
                        if (tokens[close].text == "(") ++depth;
                        else if (tokens[close].text == ")") --depth;
                    }
                    if (close == model->end) continue;
                    const auto width = conditionWidth(i + 2, close - 1);
                    if (width && *width != 1)
                        emit(result, "GJB10157.9.2.10", source,
                             tokens[i].line, tokens[i].column,
                             "if 条件为 " + std::to_string(*width) + " 位向量，应使用 1 位条件");
                }
                if (tokens[i].text != "?" || i <= model->begin + 1) continue;
                auto begin = i;
                int parens = 0, brackets = 0, braces = 0;
                while (begin > model->begin + 1) {
                    const auto candidate = begin - 1;
                    const auto& text = tokens[candidate].text;
                    if (text == ")") ++parens;
                    else if (text == "]") ++brackets;
                    else if (text == "}") ++braces;
                    else if (text == "(") {
                        if (parens == 0) break;
                        --parens;
                    } else if (text == "[") {
                        if (brackets == 0) break;
                        --brackets;
                    } else if (text == "{") {
                        if (braces == 0) break;
                        --braces;
                    } else if (parens == 0 && brackets == 0 && braces == 0 &&
                               (text == "=" || nonblockingAssignments.contains(candidate) ||
                                text == "," || text == ":" ||
                                text == "?" || text == ";")) {
                        break;
                    }
                    begin = candidate;
                }
                if (begin <= model->begin) continue;
                const auto& before = tokens[begin - 1].text;
                if (!nonblockingAssignments.contains(begin-1) &&
                    before != "=" && before != "(" && before != "," &&
                    before != ":" && before != "?") continue;
                const auto width = conditionWidth(begin, i);
                if (width && *width != 1)
                    emit(result, "GJB10157.9.2.10", source,
                         tokens[begin].line, tokens[begin].column,
                         "条件运算符条件为 " + std::to_string(*width) +
                         " 位向量，应使用 1 位条件");
            }
        }
    });
}

void checkNativeVerilogAssignmentWidths(AnalysisResult& result,
                                         std::span<const core::SourceFile> sources,
                                         const AnalysisOptions& options,
    const FrontendInputMap& frontendInputs) {
    (void)options;
    forExpandedRuleRoots(result,sources,frontendInputs,[&](const ExpandedRuleInput& input) {
        const auto& source=input.source;
        const auto tokensPtr = standardTokensView(source);
        const auto& tokens = *tokensPtr;
        for (const auto& unit : parser::parseDesignUnits(source)) {
            if (unit.kind != parser::DesignUnitKind::VerilogModule) continue;
            const auto model = fixedVerilogModuleWidthModel(
                unit, source, tokens);
            if (!model) continue;
            std::size_t body = model->begin + 2;
            int headerParens = 0;
            for (; body < model->end; ++body) {
                if (tokens[body].text == "(") ++headerParens;
                else if (tokens[body].text == ")") --headerParens;
                else if (tokens[body].text == ";" && headerParens == 0) {
                    ++body;
                    break;
                }
            }
            const auto matchingOpen = [&](std::size_t close,
                                          std::string_view left,
                                          std::string_view right)
                    -> std::optional<std::size_t> {
                int depth = 0;
                for (auto cursor = close + 1; cursor > body;) {
                    --cursor;
                    if (tokens[cursor].text == right) ++depth;
                    else if (tokens[cursor].text == left && --depth == 0)
                        return cursor;
                }
                return std::nullopt;
            };
            const auto lhsBegin = [&](std::size_t assignment)
                    -> std::optional<std::size_t> {
                if (assignment <= body) return std::nullopt;
                const auto last = assignment - 1;
                if (tokens[last].text == "]") {
                    const auto open = matchingOpen(last, "[", "]");
                    if (!open || *open == body ||
                        tokens[*open - 1].kind != parser::HdlTokenKind::Identifier)
                        return std::nullopt;
                    return *open - 1;
                }
                if (tokens[last].text == "}")
                    return matchingOpen(last, "{", "}");
                if (tokens[last].text == ")")
                    return matchingOpen(last, "(", ")");
                return tokens[last].kind == parser::HdlTokenKind::Identifier
                    ? std::optional<std::size_t>{last} : std::nullopt;
            };
            const auto rhsEnd = [&](std::size_t begin)
                    -> std::optional<std::size_t> {
                int parens = 0, brackets = 0, braces = 0;
                for (auto at = begin; at < model->end; ++at) {
                    const auto& text = tokens[at].text;
                    if (text == "(") ++parens;
                    else if (text == ")") --parens;
                    else if (text == "[") ++brackets;
                    else if (text == "]") --brackets;
                    else if (text == "{") ++braces;
                    else if (text == "}") --braces;
                    else if (text == ";" && parens == 0 && brackets == 0 && braces == 0)
                        return at;
                    if (parens < 0 || brackets < 0 || braces < 0) return std::nullopt;
                }
                return std::nullopt;
            };
            const auto stripParentheses = [&](std::size_t& first,
                                               std::size_t& last) {
                while (last > first + 1 && tokens[first].text == "(" &&
                       tokens[last - 1].text == ")") {
                    int depth = 0;
                    bool complete = true;
                    for (auto at = first; at < last; ++at) {
                        if (tokens[at].text == "(") ++depth;
                        else if (tokens[at].text == ")") --depth;
                        if (depth == 0 && at + 1 != last) { complete = false; break; }
                        if (depth < 0) { complete = false; break; }
                    }
                    if (!complete || depth != 0) break;
                    ++first;
                    --last;
                }
            };
            const auto ternarySplit = [&](std::size_t first, std::size_t last)
                    -> std::optional<std::pair<std::size_t, std::size_t>> {
                stripParentheses(first, last);
                int parens = 0, brackets = 0, braces = 0, ternaries = 0;
                std::optional<std::size_t> question;
                for (auto at = first; at < last; ++at) {
                    const auto& text = tokens[at].text;
                    if (text == "(") ++parens;
                    else if (text == ")") --parens;
                    else if (text == "[") ++brackets;
                    else if (text == "]") --brackets;
                    else if (text == "{") ++braces;
                    else if (text == "}") --braces;
                    else if (parens == 0 && brackets == 0 && braces == 0 && text == "?") {
                        if (!question) question = at;
                        ++ternaries;
                    } else if (parens == 0 && brackets == 0 && braces == 0 &&
                               text == ":" && question && --ternaries == 0) {
                        return std::pair{*question, at};
                    }
                }
                return std::nullopt;
            };
            std::size_t enclosingRhsEnd = body;
            for (auto assignment = body + 1;
                 assignment + 1 < model->end; ++assignment) {
                if (tokens[assignment].text != "=" &&
                    tokens[assignment].text != "<=") continue;
                if (tokens[assignment].text == "<=" && assignment < enclosingRhsEnd) continue;
                const auto lhsFirst = lhsBegin(assignment);
                const auto rhsLast = rhsEnd(assignment + 1);
                if (!lhsFirst || !rhsLast || assignment + 1 >= *rhsLast) continue;
                enclosingRhsEnd = std::max(enclosingRhsEnd, *rhsLast);
                const auto lhsWidth = fixedBoundedExpressionWidth(
                    *model, *lhsFirst, assignment, false);
                if (!lhsWidth) continue;
                const auto split = ternarySplit(assignment + 1, *rhsLast);
                if (split) {
                    const std::array branches{
                        std::pair{split->first + 1, split->second},
                        std::pair{split->second + 1, *rhsLast}};
                    for (std::size_t branch = 0; branch < branches.size(); ++branch) {
                        const auto width = fixedBoundedExpressionWidth(
                            *model, branches[branch].first, branches[branch].second, false);
                        if (!width || *width == *lhsWidth) continue;
                        emit(result, "GJB10157.9.1.2", source,
                             tokens[branches[branch].first].line,
                             tokens[branches[branch].first].column,
                             std::string(branch == 0 ? "三目表达式真分支" : "三目表达式假分支") +
                                 "为 " + std::to_string(*width) + " 位，赋值目标为 " +
                                 std::to_string(*lhsWidth) + " 位");
                    }
                    continue;
                }
                const auto flagZero = fixedBoundedExpressionWidth(
                    *model, assignment + 1, *rhsLast, false);
                if (!flagZero || *flagZero == *lhsWidth) continue;
                const auto flagOne = fixedBoundedExpressionWidth(
                    *model, assignment + 1, *rhsLast, true);
                if (!flagOne || *flagOne == *lhsWidth) continue;
                emit(result, "GJB10157.9.1.2", source,
                     tokens[assignment].line, tokens[assignment].column,
                     "赋值两侧位宽不一致：目标为 " +
                         std::to_string(*lhsWidth) + " 位，右值 flag-zero/flag-one 宽度为 " +
                         std::to_string(*flagZero) + "/" +
                         std::to_string(*flagOne) + " 位");
            }
        }
    });
}

void checkNativeVerilogCaseFallback(AnalysisResult& result,
                                    std::span<const core::SourceFile> sources,
                                    const AnalysisOptions& options,
    const FrontendInputMap& frontendInputs) {
    (void)options;
    forExpandedRuleRoots(result,sources,frontendInputs,[&](const ExpandedRuleInput& input) {
        const auto& source=input.source;
        const auto tokensPtr = standardTokensView(source);
        const auto& tokens = *tokensPtr;
        for (std::size_t caseToken = 0; caseToken + 2 < tokens.size(); ++caseToken) {
            const auto& kind = tokens[caseToken].text;
            if ((kind != "case" && kind != "casez" && kind != "casex") ||
                tokens[caseToken + 1].text != "(") continue;
            const auto selectorClose = closeParen(tokens, caseToken + 1);
            if (selectorClose == tokens.size()) continue;
            int depth = 1;
            auto caseEnd = selectorClose + 1;
            for (; caseEnd < tokens.size(); ++caseEnd) {
                if (tokens[caseEnd].text == "case" || tokens[caseEnd].text == "casez" ||
                    tokens[caseEnd].text == "casex") ++depth;
                else if (tokens[caseEnd].text == "endcase" && --depth == 0) break;
            }
            if (caseEnd == tokens.size()) continue;

            bool fallback = false;
            auto cursor = selectorClose + 1;
            while (cursor < caseEnd) {
                while (cursor < caseEnd && tokens[cursor].text == ";") ++cursor;
                if (cursor >= caseEnd) break;
                // Verilog permits both `default: statement` and
                // `default statement`. The latter is the native one-BLOCK
                // branch and was missed by the former generic mapping.
                if (tokens[cursor].text == "default") {
                    fallback = true;
                    break;
                }
                int round = 0, square = 0, brace = 0, ternary = 0;
                std::optional<std::size_t> colon;
                for (auto at = cursor; at < caseEnd; ++at) {
                    const auto& text = tokens[at].text;
                    if (text == "(") ++round;
                    else if (text == ")") --round;
                    else if (text == "[") ++square;
                    else if (text == "]") --square;
                    else if (text == "{") ++brace;
                    else if (text == "}") --brace;
                    else if (round == 0 && square == 0 && brace == 0 && text == "?") ++ternary;
                    else if (round == 0 && square == 0 && brace == 0 && text == ":") {
                        if (ternary > 0) --ternary;
                        else { colon = at; break; }
                    }
                    if (round < 0 || square < 0 || brace < 0) break;
                }
                if (!colon) break;
                const auto next = statementEnd(tokens, *colon + 1);
                cursor = next > *colon + 1 ? next : *colon + 1;
            }
            if (!fallback) {
                const auto& token = tokens[caseToken];
                emit(result, "GJB10157.9.2.1", source,
                     token.line, token.column,
                     "case 语句缺少 default 回退分支");
            }
        }
    });
}

struct NativeCaseOverlapLabel {
    enum class Kind { Constant, Name } kind{Kind::Constant};
    // Yosys RTLIL state bytes used by the recovered native comparison:
    // 0/1 are binary values, 2/3 preserve X/Z, and 4 is don't-care.
    // Bits are stored least-significant first, matching the native vector.
    std::vector<unsigned char> states;
    std::string name;
    std::string display;
    std::size_t token{};
    bool computed{};
    bool signedValue{};
    bool valueQualified{true};
    bool parameterBound{};
};

std::optional<NativeCaseOverlapLabel> nativeCaseParameterLabel(
    const std::vector<parser::HdlToken>&, std::size_t, std::size_t,
    std::string_view, bool, const VerilogConstantExpressions&, bool);

std::optional<NativeCaseOverlapLabel> nativeCaseComparisonLabel(
    const std::vector<parser::HdlToken>&, std::size_t, std::size_t,
    std::string_view, bool, const VerilogConstantExpressions*, bool);

std::optional<NativeCaseOverlapLabel> nativeCaseOverlapLabel(
    const std::vector<parser::HdlToken>& tokens, std::size_t begin,
    std::size_t end, std::string_view caseKind,
    bool allowComparison = false, bool firstInGroup = true,
    const VerilogConstantExpressions* symbols = nullptr, bool systemVerilog = false) {
    if (allowComparison && symbols)
        if (auto value = nativeCaseParameterLabel(tokens, begin, end, caseKind,
                                                 firstInGroup, *symbols, systemVerilog))
            return value;
    if (begin + 1 != end) return allowComparison
        ? nativeCaseComparisonLabel(tokens, begin, end, caseKind, firstInGroup, symbols, systemVerilog)
        : std::nullopt;
    const auto& token = tokens[begin];
    if (token.kind == parser::HdlTokenKind::Identifier) {
        return NativeCaseOverlapLabel{NativeCaseOverlapLabel::Kind::Name, {},
                                      token.text, token.text, begin};
    }
    if (token.kind != parser::HdlTokenKind::Number) return std::nullopt;

    auto text = lower(token.text);
    text.erase(std::remove(text.begin(), text.end(), '_'), text.end());
    NativeCaseOverlapLabel label;
    label.kind = NativeCaseOverlapLabel::Kind::Constant;
    label.display = token.text;
    label.token = begin;

    const auto finish = [&]() {
        const char mode = caseKind == "casex" ? 'x' : caseKind == "casez" ? 'z' : 0;
        const auto own = detail::nativeVerilogLiteralBits(token.text, mode);
        // Do not let legacy truncation or an unqualified literal constructor
        // supply a new expression/pruning fact. Preserve existing raw checks.
        label.valueQualified = own && !own->unbasedFill && own->bits == label.states &&
            own->signedValue == label.signedValue;
        return label;
    };

    const auto appendBinaryValue = [&](unsigned value, unsigned count) {
        for (unsigned bit = 0; bit < count; ++bit)
            label.states.push_back(static_cast<unsigned char>((value >> bit) & 1U));
    };
    const auto apostrophe = text.find('\'');
    label.signedValue = apostrophe == std::string::npos ||
        (apostrophe + 1 < text.size() && text[apostrophe + 1] == 's');
    if (apostrophe == std::string::npos) {
        unsigned long long value = 0;
        const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
        if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size())
            return std::nullopt;
        // Unsized integer constants are represented by the Verilog frontend at
        // integer width.  This bounded adapter handles nonnegative values only.
        for (unsigned bit = 0; bit < 32; ++bit)
            label.states.push_back(static_cast<unsigned char>((value >> bit) & 1ULL));
        return finish();
    }
    if (apostrophe == 0) return std::nullopt;
    std::size_t width = 0;
    const auto widthParsed = std::from_chars(
        text.data(), text.data() + apostrophe, width);
    if (widthParsed.ec != std::errc{} ||
        widthParsed.ptr != text.data() + apostrophe || width == 0 || width > 4096)
        return std::nullopt;
    auto baseAt = apostrophe + 1;
    if (baseAt < text.size() && text[baseAt] == 's') ++baseAt;
    if (baseAt >= text.size()) return std::nullopt;
    const char base = text[baseAt++];
    if (baseAt >= text.size()) return std::nullopt;

    const auto stateForMeta = [&](char digit) -> std::optional<unsigned char> {
        if (digit == '?') return 4;
        if (digit == 'z') return caseKind == "casez" || caseKind == "casex" ? 4 : 3;
        if (digit == 'x') return caseKind == "casex" ? 4 : 2;
        return std::nullopt;
    };
    if (base == 'd') {
        unsigned long long value = 0;
        const auto parsed = std::from_chars(
            text.data() + baseAt, text.data() + text.size(), value);
        if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size())
            return std::nullopt;
        for (std::size_t bit = 0; bit < width; ++bit)
            label.states.push_back(static_cast<unsigned char>(
                bit < 64 ? ((value >> bit) & 1ULL) : 0));
        return finish();
    }
    const unsigned digitBits = base == 'b' ? 1U : base == 'o' ? 3U : base == 'h' ? 4U : 0U;
    if (digitBits == 0) return std::nullopt;
    for (auto position = text.size(); position-- > baseAt;) {
        const char digit = text[position];
        if (const auto state = stateForMeta(digit)) {
            label.states.insert(label.states.end(), digitBits, *state);
            continue;
        }
        unsigned value = 0;
        if (digit >= '0' && digit <= '9') value = static_cast<unsigned>(digit - '0');
        else if (digit >= 'a' && digit <= 'f') value = 10U + static_cast<unsigned>(digit - 'a');
        else return std::nullopt;
        if (value >= (1U << digitBits)) return std::nullopt;
        appendBinaryValue(value, digitBits);
    }
    // 1800d1350/1800d1e40 extend an explicit literal with its leading
    // unknown state, including Sa after case-mode conversion. A leading
    // known 1 still pads with zero; this is literal construction, not sign extension.
    const auto extension = !label.states.empty() && label.states.back() > 1
        ? label.states.back() : static_cast<unsigned char>(0);
    label.states.resize(width, extension);
    return finish();
}

// Original declaration actions 340/338 preserve the initializer as a child;
// named constants are cloned before case comparison. Bind only preceding,
// direct-module immutable numeric declarations here, including one explicit
// integer-bound range and recovered integer/vector atoms; overrides remain unknown.
std::optional<detail::NativeVerilogLiteralBits> nativeCaseLocalParameter(
    const std::vector<parser::HdlToken>& tokens,
    const VerilogConstantExpressions& symbols, std::size_t index, bool systemVerilog) {
    const auto binding = symbols.localParameter(index);
    if (!binding || binding->end > index || binding->begin + 1 != binding->end)
        return std::nullopt;
    std::optional<std::size_t> module, declarationModule;
    std::size_t nested = 0;
    bool moduleHeader = false, directDeclaration = false;
    for (std::size_t at = 0; at <= index; ++at) {
        const auto& word = tokens[at].text;
        if (word == "module") { module = at; moduleHeader = true; }
        else if (word == "endmodule") module.reset();
        if (at == binding->declaration) {
            declarationModule = module;
            directDeclaration = module && !moduleHeader && nested == 0;
        }
        if (word == "begin" || word == "function" || word == "task" ||
            word == "generate" || word == "class" || word == "package" ||
            word == "interface" || word == "program" || word == "fork" ||
            word == "checker" || word == "clocking" || word == "covergroup") ++nested;
        else if (word == "end" || word == "endfunction" || word == "endtask" ||
                 word == "endgenerate" || word == "endclass" || word == "endpackage" ||
                 word == "endinterface" || word == "endprogram" || word == "join" ||
                 word == "join_any" || word == "join_none" || word == "endchecker" ||
                 word == "endclocking" || word == "endgroup") {
            if (nested == 0) return std::nullopt;
            --nested;
        }
        if (module && word == ";") moduleHeader = false;
    }
    if (!directDeclaration || !module || module != declarationModule)
        return std::nullopt;
    bool found = false;
    auto at = binding->declaration + 1;
    std::optional<bool> declaredSign;
    std::optional<std::size_t> atomWidth;
    bool vectorAtom = false;
    if (at < tokens.size()) {
        const auto& atom = tokens[at].text;
        if (atom == "integer" || (systemVerilog && atom == "int")) atomWidth = 32;
        else if (systemVerilog && atom == "shortint") atomWidth = 16;
        else if (systemVerilog && atom == "longint") atomWidth = 64;
        else if (systemVerilog && atom == "byte") atomWidth = 8;
        else if (atom == "reg" || (systemVerilog && atom == "logic")) {
            atomWidth = 1;
            vectorAtom = true;
        }
        if (atomWidth) {
            ++at;
            declaredSign = !vectorAtom;
        }
    }
    if (at < tokens.size() && (tokens[at].text == "signed" || tokens[at].text == "unsigned"))
        declaredSign = tokens[at++].text == "signed";
    std::optional<std::size_t> declaredWidth = atomWidth;
    if (at < tokens.size() && tokens[at].text == "[") {
        // Original grammar rejects extra packed ranges on integer atom types.
        if (atomWidth && !vectorAtom) return std::nullopt;
        ++at;
        const auto bound = [&]() -> std::optional<std::int64_t> {
            bool negative = false;
            if (at < tokens.size() && tokens[at].text == "-") { negative = true; ++at; }
            if (at >= tokens.size()) return std::nullopt;
            const auto& text = tokens[at++].text;
            std::uint64_t number = 0;
            const auto [last, error] = std::from_chars(text.data(), text.data() + text.size(), number);
            if (error != std::errc{} || last != text.data() + text.size() ||
                number > (negative ? 2147483648ULL : 2147483647ULL)) return std::nullopt;
            return negative ? -static_cast<std::int64_t>(number) : static_cast<std::int64_t>(number);
        };
        const auto left = bound();
        if (!left || at >= tokens.size() || tokens[at++].text != ":") return std::nullopt;
        const auto right = bound();
        if (!right || at >= tokens.size() || tokens[at++].text != "]") return std::nullopt;
        const auto width = (*left >= *right ? *left - *right : *right - *left) + 1;
        if (width > 4096) return std::nullopt;
        declaredWidth = static_cast<std::size_t>(width);
    }
    // Untyped, unranged signed/unsigned still has a separate producer contract.
    // Do not generalize it from a recovered explicit type or range.
    if (declaredSign && !declaredWidth) return std::nullopt;
    for (;;) {
        if (at + 3 >= tokens.size() || tokens[at].kind != parser::HdlTokenKind::Identifier ||
            tokens[at + 1].text != "=" || tokens[at + 2].kind != parser::HdlTokenKind::Number)
            return std::nullopt;
        found = found || at + 2 == binding->begin;
        at += 3;
        if (tokens[at].text == ";") break;
        if (tokens[at++].text != ",") return std::nullopt;
    }
    if (!found) return std::nullopt;
    const auto admitted = nativeCaseOverlapLabel(tokens, binding->begin, binding->end, "case");
    if (!admitted || !admitted->valueQualified) return std::nullopt;
    // A declaration is constructed outside the case lexical-mode stack.
    // In particular, casex cannot reinterpret named X/Z operands as Sa.
    auto value = detail::nativeVerilogLiteralBits(tokens[binding->begin].text, 0);
    if (value && declaredWidth) {
        // 180919a3f extends using the initializer sign before 180919adb assigns
        // the declaration sign. An unsigned declaration can therefore receive
        // sign-extended bits from a signed initializer.
        value->bits.resize(*declaredWidth, value->signedValue ? value->bits.back() : 0);
        value->signedValue = declaredSign.value_or(false);
    }
    return value;
}

// A resolved parameter reference is cloned as a constant before the original
// case simplifier normalizes its first label. Declaration literals use mode 0.
std::optional<NativeCaseOverlapLabel> nativeCaseParameterLabel(
    const std::vector<parser::HdlToken>& tokens, std::size_t begin, std::size_t end,
    std::string_view caseKind, bool firstInGroup,
    const VerilogConstantExpressions& symbols, bool systemVerilog) {
    const auto originalBegin = begin, originalEnd = end;
    while (begin < end && tokens[begin].text == "(" && closeParen(tokens, begin) == end - 1) {
        ++begin;
        --end;
    }
    if (begin + 1 != end || tokens[begin].kind != parser::HdlTokenKind::Identifier)
        return std::nullopt;
    const auto value = nativeCaseLocalParameter(tokens, symbols, begin, systemVerilog);
    if (!value) return std::nullopt;
    NativeCaseOverlapLabel result;
    result.token = begin;
    result.computed = result.parameterBound = true;
    result.name = tokens[begin].text;
    result.signedValue = value->signedValue;
    for (auto state : value->bits) {
        if (firstInGroup && ((caseKind == "casex" && (state == 2 || state == 3)) ||
                            (caseKind == "casez" && state == 3))) state = 4;
        result.states.push_back(state);
    }
    for (auto at = originalBegin; at < originalEnd; ++at) result.display += tokens[at].text;
    return result;
}

// Source bridge: native lexer accepts -> grammar 673..680 -> AST 34..3b;
// complete literal comparisons in the default frontend's fine-enabled path.
// This intentionally does not reuse the later RTLIL optimizer's admission rules.
std::optional<NativeCaseOverlapLabel> nativeCaseComparisonLabel(
    const std::vector<parser::HdlToken>& tokens, std::size_t begin,
    std::size_t end, std::string_view caseKind, bool firstInGroup,
    const VerilogConstantExpressions* symbols, bool systemVerilog) {
    const auto originalBegin = begin, originalEnd = end;
    const auto strip = [&](std::size_t& first, std::size_t& last) {
        while (first < last && tokens[first].text == "(" &&
               closeParen(tokens, first) == last - 1) { ++first; --last; }
    };
    strip(begin, end);
    std::optional<std::size_t> operation;
    int depth = 0;
    for (auto at = begin; at < end; ++at) {
        const auto& text = tokens[at].text;
        if (text == "(") ++depth;
        else if (text == ")") --depth;
        else if (depth == 0 && (text == "<" || text == "<=" || text == "==" ||
                 text == "!=" || text == "===" || text == "!==" || text == ">=" || text == ">")) {
            if (operation) return std::nullopt;
            operation = at;
        }
        if (depth < 0) return std::nullopt;
    }
    if (!operation || depth != 0) return std::nullopt;
    const char mode = caseKind == "casex" ? 'x' : caseKind == "casez" ? 'z' : 0;
    const auto operand = [&](std::size_t first, std::size_t last)
        -> std::optional<detail::NativeVerilogLiteralBits> {
        strip(first, last);
        if (first + 1 != last) return std::nullopt;
        if (tokens[first].kind == parser::HdlTokenKind::Identifier && symbols)
            return nativeCaseLocalParameter(tokens, *symbols, first, systemVerilog);
        if (tokens[first].kind != parser::HdlTokenKind::Number) return std::nullopt;
        const auto admitted = nativeCaseOverlapLabel(tokens, first, last, caseKind);
        if (!admitted || admitted->kind != NativeCaseOverlapLabel::Kind::Constant ||
            !admitted->valueQualified) return std::nullopt;
        auto value = detail::nativeVerilogLiteralBits(tokens[first].text, mode);
        // Unbased context-fill literals have a separate frontend constructor.
        if (!value || value->unbasedFill) return std::nullopt;
        return value;
    };
    const auto left = operand(begin, *operation), right = operand(*operation + 1, end);
    if (!left || !right) return std::nullopt;
    const bool sign = left->signedValue && right->signedValue;
    const auto width = std::max(left->bits.size(), right->bits.size());
    std::vector<std::int64_t> a(left->bits.begin(), left->bits.end());
    std::vector<std::int64_t> b(right->bits.begin(), right->bits.end());
    a.resize(width, sign ? a.back() : 0); b.resize(width, sign ? b.back() : 0);
    const auto value = detail::nativeComparisonBits(a, b, tokens[*operation].text, sign, 1);
    if (!value) return std::nullopt;
    NativeCaseOverlapLabel result;
    result.token = originalBegin; result.computed = true;
    for (auto state : *value) {
        if (firstInGroup && ((mode == 'x' && (state == 2 || state == 3)) ||
                            (mode == 'z' && state == 3))) state = 4;
        result.states.push_back(static_cast<unsigned char>(state));
    }
    for (auto at = originalBegin; at < originalEnd; ++at) result.display += tokens[at].text;
    return result;
}

bool nativeCaseLabelsOverlap(const NativeCaseOverlapLabel& left,
                             const NativeCaseOverlapLabel& right) {
    if ((left.computed && !right.valueQualified) || (right.computed && !left.valueQualified))
        return false;
    if (left.kind != right.kind) return false;
    if (left.kind == NativeCaseOverlapLabel::Kind::Name)
        return left.name == right.name;
    const auto shared = std::min(left.states.size(), right.states.size());
    for (std::size_t bit = 0; bit < shared; ++bit) {
        const auto a = left.states[bit];
        const auto b = right.states[bit];
        if (a != 4 && b != 4 && a != b) return false;
    }
    const auto& longer = left.states.size() > right.states.size()
        ? left.states : right.states;
    for (auto bit = shared; bit < longer.size(); ++bit)
        if (longer[bit] == 1) return false;
    return true;
}

void checkNativeVerilogCaseOverlap(AnalysisResult& result,
                                   std::span<const core::SourceFile> sources,
                                   const AnalysisOptions& options,
    const FrontendInputMap& frontendInputs) {
    (void)options;
    forExpandedRuleRoots(result,sources,frontendInputs,[&](const ExpandedRuleInput& input) {
        const auto& source=input.source;
        const auto tokensPtr = standardTokensView(source);
        const auto& tokens = *tokensPtr;
        const auto units = parser::parseDesignUnits(source);
        const VerilogConstantExpressions symbols(tokens);
        const auto qualifiedCaseScope = [&](std::size_t caseAt) {
            int subroutines = 0;
            for (std::size_t at = 0; at < caseAt; ++at) {
                if (tokens[at].text == "function" || tokens[at].text == "task") ++subroutines;
                else if (tokens[at].text == "endfunction" || tokens[at].text == "endtask") {
                    if (--subroutines < 0) return false;
                }
            }
            return subroutines == 0;
        };
        const auto runtimeInputSelector = [&](std::size_t first, std::size_t last,
                                               std::size_t caseAt) {
            while (first < last && tokens[first].text == "(" &&
                   closeParen(tokens, first) == last - 1) { ++first; --last; }
            if (first + 1 != last || tokens[first].kind != parser::HdlTokenKind::Identifier)
                return false;
            const auto& name = tokens[first].text;
            auto module = caseAt;
            while (module > 0 && tokens[module].text != "module") --module;
            if (tokens[module].text != "module") return false;
            int functions = 0;
            for (auto at = module; at < caseAt; ++at) {
                if (tokens[at].text == "function" || tokens[at].text == "task") ++functions;
                if (tokens[at].text == "endfunction" || tokens[at].text == "endtask") --functions;
                // A local constant may shadow an input port. Preserve unknown
                // ownership rather than borrowing the module port's value class.
                if (tokens[at].text == "parameter" || tokens[at].text == "localparam") {
                    for (auto item = at + 1; item < caseAt && tokens[item].text != ";"; ++item)
                        if (tokens[item].text == name) return false;
                }
            }
            if (functions != 0) return false;
            return std::ranges::any_of(units, [&](const auto& unit) {
                return unit.kind == parser::DesignUnitKind::VerilogModule &&
                    (unit.location.line == tokens[module].line ||
                     (module + 1 < tokens.size() && unit.location.line == tokens[module + 1].line)) &&
                    unit.duplicatePortDeclarations.empty() &&
                    module + 1 < tokens.size() &&
                    unit.name == tokens[module + 1].text &&
                    std::ranges::any_of(unit.ports, [&](const auto& port) {
                        return port.name == name && port.direction == parser::PortDirection::Input &&
                            !port.hasDefault;
                    });
            });
        };
        for (std::size_t caseToken = 0; caseToken + 2 < tokens.size(); ++caseToken) {
            const auto& caseKind = tokens[caseToken].text;
            if ((caseKind != "case" && caseKind != "casez" && caseKind != "casex") ||
                tokens[caseToken + 1].text != "(") continue;
            const auto selectorClose = closeParen(tokens, caseToken + 1);
            if (selectorClose == tokens.size()) continue;
            int depth = 1;
            auto caseEnd = selectorClose + 1;
            for (; caseEnd < tokens.size(); ++caseEnd) {
                if (tokens[caseEnd].text == "case" || tokens[caseEnd].text == "casez" ||
                    tokens[caseEnd].text == "casex") ++depth;
                else if (tokens[caseEnd].text == "endcase" && --depth == 0) break;
            }
            if (caseEnd == tokens.size()) continue;

            auto selectorBegin = caseToken + 2, selectorEnd = selectorClose;
            while (selectorBegin < selectorEnd && tokens[selectorBegin].text == "(" &&
                   closeParen(tokens, selectorBegin) == selectorEnd - 1) {
                ++selectorBegin; --selectorEnd;
            }
            const bool qualifiedScope = qualifiedCaseScope(caseToken);
            auto selector = nativeCaseOverlapLabel(tokens, selectorBegin, selectorEnd, caseKind);
            if (qualifiedScope)
                if (auto value = nativeCaseParameterLabel(tokens, selectorBegin, selectorEnd,
                        caseKind, false, symbols,
                        source.language() == core::HdlLanguage::SystemVerilog))
                    selector = std::move(value);
            const bool constantSelector = qualifiedScope && selector && selector->valueQualified &&
                selector->kind == NativeCaseOverlapLabel::Kind::Constant;
            const bool allowComputed = qualifiedScope && (constantSelector ||
                runtimeInputSelector(selectorBegin, selectorEnd, caseToken));
            struct Group {
                std::vector<NativeCaseOverlapLabel> labels;
                bool complete{true};
                bool defaultGroup{};
            };
            std::vector<Group> groups;
            bool completeCase = true;
            auto cursor = selectorClose + 1;
            while (cursor < caseEnd) {
                while (cursor < caseEnd && tokens[cursor].text == ";") ++cursor;
                if (cursor >= caseEnd) break;
                const auto labelsBegin = cursor;
                int round = 0, square = 0, brace = 0, ternary = 0;
                std::optional<std::size_t> colon;
                for (; cursor < caseEnd; ++cursor) {
                    const auto& text = tokens[cursor].text;
                    if (text == "(") ++round;
                    else if (text == ")") --round;
                    else if (text == "[") ++square;
                    else if (text == "]") --square;
                    else if (text == "{") ++brace;
                    else if (text == "}") --brace;
                    else if (round == 0 && square == 0 && brace == 0 && text == "?") ++ternary;
                    else if (round == 0 && square == 0 && brace == 0 && text == ":") {
                        if (ternary > 0) --ternary;
                        else { colon = cursor; break; }
                    }
                    if (round < 0 || square < 0 || brace < 0) break;
                }
                if (!colon || labelsBegin >= *colon) { completeCase = false; break; }
                Group group;
                group.defaultGroup = tokens[labelsBegin].text == "default";
                if (tokens[labelsBegin].text != "default") {
                    auto labelBegin = labelsBegin;
                    round = square = brace = ternary = 0;
                    for (auto at = labelsBegin; at <= *colon; ++at) {
                        if (at < *colon) {
                            const auto& text = tokens[at].text;
                            if (text == "(") ++round;
                            else if (text == ")") --round;
                            else if (text == "[") ++square;
                            else if (text == "]") --square;
                            else if (text == "{") ++brace;
                            else if (text == "}") --brace;
                            else if (round == 0 && square == 0 && brace == 0 && text == "?") ++ternary;
                            else if (round == 0 && square == 0 && brace == 0 &&
                                     text == ":" && ternary > 0) --ternary;
                        }
                        if (at != *colon && !(tokens[at].text == "," && round == 0 &&
                            square == 0 && brace == 0 && ternary == 0)) continue;
                        if (const auto label = nativeCaseOverlapLabel(
                                tokens, labelBegin, at, caseKind, allowComputed,
                                labelBegin == labelsBegin, &symbols,
                                source.language() == core::HdlLanguage::SystemVerilog)) group.labels.push_back(*label);
                        else group.complete = false;
                        labelBegin = at + 1;
                    }
                }
                groups.push_back(std::move(group));
                const auto next = statementEnd(tokens, *colon + 1);
                cursor = next > *colon + 1 ? next : *colon + 1;
            }
            const bool fullyKnownSelector = constantSelector && std::ranges::all_of(
                selector->states, [](auto state) { return state < 2; });
            const bool constantGroups = completeCase && std::ranges::all_of(groups, [](const auto& group) {
                return group.complete && std::ranges::all_of(group.labels, [](const auto& label) {
                    return label.kind == NativeCaseOverlapLabel::Kind::Constant && label.valueQualified;
                });
            });
            // Preserve pre-existing literal/name behavior when the selector's
            // folding depends on unqualified engineering context. New computed
            // labels cannot supply source facts to a partially known case.
            if (fullyKnownSelector && !constantGroups)
                for (auto& group : groups) {
                    // Incomplete ownership cannot justify new pruning. Retain
                    // the earlier direct-name comparison when withdrawing a
                    // newly recovered binding, just as for computed labels.
                    for (auto& label : group.labels)
                        if (label.parameterBound && label.display == label.name) {
                            label.kind = NativeCaseOverlapLabel::Kind::Name;
                            label.states.clear();
                            label.computed = label.parameterBound = false;
                            label.signedValue = false;
                        }
                    std::erase_if(group.labels, [](const auto& label) { return label.computed; });
                }
            bool jointSign = constantSelector && selector->signedValue;
            auto jointWidth = constantSelector ? selector->states.size() : std::size_t{0};
            for (const auto& group : groups) for (const auto& label : group.labels) {
                jointSign = jointSign && label.signedValue;
                jointWidth = std::max(jointWidth, label.states.size());
            }
            std::vector<NativeCaseOverlapLabel> labels;
            for (const auto& group : groups) {
                bool keep = true, finalMatch = false;
                if (fullyKnownSelector && constantGroups && !group.defaultGroup) {
                    keep = false;
                    for (const auto& label : group.labels) {
                        if (std::ranges::any_of(label.states, [](auto state) { return state > 1; })) {
                            keep = true; break;
                        }
                        auto a = selector->states, b = label.states;
                        a.resize(jointWidth, jointSign ? a.back() : 0);
                        b.resize(jointWidth, jointSign ? b.back() : 0);
                        if (a == b) { keep = true; finalMatch = true; break; }
                    }
                }
                if (!keep) continue;
                for (const auto& label : group.labels) {
                    for (const auto& previous : labels) {
                        if (!nativeCaseLabelsOverlap(previous, label)) continue;
                        const auto& atToken = tokens[label.token];
                        const auto& previousToken = tokens[previous.token];
                        const auto previousLocation = input.view.report(previousToken.line, previousToken.column);
                        const auto currentLocation = input.view.report(atToken.line, atToken.column);
                        const auto previousFile = previousLocation.file.lexically_normal() ==
                                currentLocation.file.lexically_normal()
                            ? std::string{} : core::pathToGenericUtf8(previousLocation.file) + "，";
                        emit(result, "GJB10157.9.2.7", source, atToken.line, atToken.column,
                             "case 选择项 " + label.display + " 与先前选择项 " + previous.display +
                             "（" + previousFile + "第 " + std::to_string(previousLocation.line) +
                             " 行第 " + std::to_string(previousLocation.column) + " 列）重叠");
                    }
                    labels.push_back(label);
                }
                if (finalMatch) break;
            }
        }
    });
}

void checkNativeVerilogCaseItemWidths(AnalysisResult& result,
                                      std::span<const core::SourceFile> sources,
                                      const AnalysisOptions& options,
    const FrontendInputMap& frontendInputs) {
    (void)options;
    std::optional<ExpandedWidthProject> widthProjectFallback;
    const auto& project = cachedExpandedWidthProject(sources, frontendInputs, widthProjectFallback);
    forExpandedRuleRoots(result,sources,frontendInputs,[&](const ExpandedRuleInput& input) {
        const auto& source=input.source;
        const auto tokensPtr = standardTokensView(source);
        const auto& tokens = *tokensPtr;
        const auto units = parser::parseDesignUnits(source);
        for (const auto& unit : units) {
            if (unit.kind != parser::DesignUnitKind::VerilogModule) continue;
            const auto model = fixedVerilogModuleWidthModel(
                unit, source, tokens,
                project.allowDefaults(unit.name));
            if (!model) continue;

            const auto skipBalanced = [&](std::size_t open,
                                          std::string_view left,
                                          std::string_view right,
                                          std::size_t limit) {
                int depth = 0;
                for (auto at = open; at < limit; ++at) {
                    if (tokens[at].text == left) ++depth;
                    else if (tokens[at].text == right && --depth == 0)
                        return at + 1;
                    if (depth < 0) return limit;
                }
                return limit;
            };
            const auto skipStatement = [&](auto&& self, std::size_t at,
                                           std::size_t limit) -> std::size_t {
                if (at >= limit) return limit;
                if (tokens[at].text == ";") return at + 1;
                if (tokens[at].text == "begin") {
                    int depth = 1;
                    for (auto cursor = at + 1; cursor < limit; ++cursor) {
                        if (tokens[cursor].text == "begin") ++depth;
                        else if (tokens[cursor].text == "end" && --depth == 0) {
                            auto next = cursor + 1;
                            if (next + 1 < limit && tokens[next].text == ":" &&
                                tokens[next + 1].kind == parser::HdlTokenKind::Identifier)
                                next += 2;
                            return next;
                        }
                    }
                    return limit;
                }
                if (tokens[at].text == "case" || tokens[at].text == "casez" ||
                    tokens[at].text == "casex") {
                    int depth = 1;
                    for (auto cursor = at + 1; cursor < limit; ++cursor) {
                        if (tokens[cursor].text == "case" ||
                            tokens[cursor].text == "casez" ||
                            tokens[cursor].text == "casex") ++depth;
                        else if (tokens[cursor].text == "endcase" && --depth == 0)
                            return cursor + 1;
                    }
                    return limit;
                }
                if (tokens[at].text == "if") {
                    auto cursor = at + 1;
                    if (cursor >= limit || tokens[cursor].text != "(") return at + 1;
                    cursor = skipBalanced(cursor, "(", ")", limit);
                    if (cursor >= limit) return limit;
                    cursor = self(self, cursor, limit);
                    if (cursor < limit && tokens[cursor].text == "else")
                        cursor = self(self, cursor + 1, limit);
                    return cursor;
                }
                if (tokens[at].text == "for" || tokens[at].text == "while" ||
                    tokens[at].text == "repeat") {
                    auto cursor = at + 1;
                    if (cursor >= limit || tokens[cursor].text != "(") return at + 1;
                    cursor = skipBalanced(cursor, "(", ")", limit);
                    return cursor < limit ? self(self, cursor, limit) : limit;
                }
                if (tokens[at].text == "forever")
                    return self(self, at + 1, limit);
                if (tokens[at].text == "fork") {
                    int depth = 1;
                    for (auto cursor = at + 1; cursor < limit; ++cursor) {
                        if (tokens[cursor].text == "fork") ++depth;
                        else if ((tokens[cursor].text == "join" ||
                                  tokens[cursor].text == "join_any" ||
                                  tokens[cursor].text == "join_none") && --depth == 0)
                            return cursor + 1;
                    }
                    return limit;
                }
                int parens = 0, brackets = 0, braces = 0;
                for (auto cursor = at; cursor < limit; ++cursor) {
                    const auto& text = tokens[cursor].text;
                    if (text == "(") ++parens;
                    else if (text == ")") --parens;
                    else if (text == "[") ++brackets;
                    else if (text == "]") --brackets;
                    else if (text == "{") ++braces;
                    else if (text == "}") --braces;
                    else if (text == ";" && parens == 0 && brackets == 0 && braces == 0)
                        return cursor + 1;
                    else if ((text == "end" || text == "endcase") &&
                             parens == 0 && brackets == 0 && braces == 0)
                        return cursor;
                    if (parens < 0 || brackets < 0 || braces < 0) return cursor;
                }
                return limit;
            };

            for (auto caseToken = model->begin + 1;
                 caseToken + 2 < model->end; ++caseToken) {
                if (tokens[caseToken].text != "case" ||
                    tokens[caseToken + 1].text != "(") continue;
                const auto afterSelector = skipBalanced(
                    caseToken + 1, "(", ")", model->end);
                if (afterSelector >= model->end) continue;
                int caseDepth = 1;
                auto caseEnd = afterSelector;
                for (; caseEnd < model->end; ++caseEnd) {
                    if (tokens[caseEnd].text == "case" ||
                        tokens[caseEnd].text == "casez" ||
                        tokens[caseEnd].text == "casex") ++caseDepth;
                    else if (tokens[caseEnd].text == "endcase" && --caseDepth == 0)
                        break;
                }
                if (caseEnd >= model->end) continue;
                const auto selectorWidth = fixedBoundedExpressionWidth(
                    *model, caseToken + 2, afterSelector - 1, false);
                auto cursor = afterSelector;
                while (cursor < caseEnd) {
                    while (cursor < caseEnd && tokens[cursor].text == ";") ++cursor;
                    if (cursor >= caseEnd) break;
                    const auto labelsBegin = cursor;
                    int parens = 0, brackets = 0, braces = 0, ternaries = 0;
                    std::optional<std::size_t> colon;
                    for (; cursor < caseEnd; ++cursor) {
                        const auto& text = tokens[cursor].text;
                        if (text == "(") ++parens;
                        else if (text == ")") --parens;
                        else if (text == "[") ++brackets;
                        else if (text == "]") --brackets;
                        else if (text == "{") ++braces;
                        else if (text == "}") --braces;
                        else if (parens == 0 && brackets == 0 && braces == 0 &&
                                 text == "?") ++ternaries;
                        else if (parens == 0 && brackets == 0 && braces == 0 &&
                                 text == ":") {
                            if (ternaries > 0) --ternaries;
                            else { colon = cursor; break; }
                        }
                        if (parens < 0 || brackets < 0 || braces < 0) break;
                    }
                    if (!colon || labelsBegin >= *colon) break;
                    const bool defaultGroup = tokens[labelsBegin].text == "default";
                    if (!defaultGroup) {
                        std::size_t label = labelsBegin;
                        parens = brackets = braces = ternaries = 0;
                        for (auto at = labelsBegin; at <= *colon; ++at) {
                            if (at < *colon) {
                                const auto& text = tokens[at].text;
                                if (text == "(") ++parens;
                                else if (text == ")") --parens;
                                else if (text == "[") ++brackets;
                                else if (text == "]") --brackets;
                                else if (text == "{") ++braces;
                                else if (text == "}") --braces;
                                else if (parens == 0 && brackets == 0 && braces == 0 &&
                                         text == "?") ++ternaries;
                                else if (parens == 0 && brackets == 0 && braces == 0 &&
                                         text == ":" && ternaries > 0) --ternaries;
                            }
                            if (at != *colon && !(tokens[at].text == "," &&
                                parens == 0 && brackets == 0 && braces == 0 &&
                                ternaries == 0)) continue;
                            if (label < at) {
                                const auto itemWidth = fixedBoundedExpressionWidth(
                                    *model, label, at, false);
                                // C-CL05: Never treat an unknown selector width (!selectorWidth)
                                // as a proven width-mismatch error; report only when both selector
                                // and item widths are statically known and provably unequal.
                                if (itemWidth && selectorWidth &&
                                    *itemWidth != *selectorWidth) {
                                    emit(result, "GJB10157.9.2.3", source,
                                         tokens[label].line, tokens[label].column,
                                         "case 选择项为 " + std::to_string(*itemWidth) +
                                             " 位，选择器为 " + std::to_string(*selectorWidth) + " 位");
                                }
                            }
                            label = at + 1;
                        }
                    }
                    const auto next = skipStatement(
                        skipStatement, *colon + 1, caseEnd);
                    cursor = next > *colon + 1 ? next : *colon + 1;
                }
            }
        }
    });
}

// Own virtual models and tokens together; joins never use reported offsets.
// Duplicate ownership is indexed before width-model admission, so a definition
// with an unresolved width cannot silently disappear from uniqueness checks.
struct ExpandedProjectInputs {
    struct Root {
        parser::FrontendSourceView view;
        std::shared_ptr<const std::vector<parser::HdlToken>> tokensPtr;
        std::shared_ptr<const std::vector<parser::DesignUnitInfo>> unitsPtr;
        Root(const core::SourceFile& source,const parser::FrontendPreprocessorResult& frame)
            :view(source,frame),tokensPtr(standardTokensView(view.input())),
             unitsPtr(parser::parseDesignUnitsView(view.input())) {}
        const std::vector<parser::HdlToken>& tokens() const { return *tokensPtr; }
        const std::vector<parser::DesignUnitInfo>& units() const { return *unitsPtr; }
    };
    struct Binding { const Root* root;const parser::DesignUnitInfo* unit; };
    std::vector<Root> roots;
    std::map<std::string,std::vector<Binding>> owners;
    bool inputsAvailable{true};
    ExpandedProjectInputs(std::span<const core::SourceFile> sources,
                          const FrontendInputMap& inputs) {
        roots.reserve(sources.size());
        for(const auto& source:sources) {
            if(source.language()!=core::HdlLanguage::Verilog&&
               source.language()!=core::HdlLanguage::SystemVerilog)continue;
            const auto found=inputs.find(&source);
            if(found==inputs.end()||!found->second||!found->second->issues.empty()) {
                inputsAvailable=false;
                continue;
            }
            roots.emplace_back(source,*found->second);
        }
        for(const auto& root:roots)for(const auto& unit:root.units())
            if(unit.kind==parser::DesignUnitKind::VerilogModule)
                owners[unit.name].push_back({&root,&unit});
    }
    const Binding* unique(const std::string& name) const {
        if(!inputsAvailable)return nullptr;
        const auto found=owners.find(name);
        return found!=owners.end()&&found->second.size()==1?&found->second.front():nullptr;
    }
};

void checkNativeVerilogPortConnectionWidths(AnalysisResult& result,
                                             std::span<const core::SourceFile> sources,
                                             const AnalysisOptions& options,
    const FrontendInputMap& frontendInputs) {
    (void)options;
    const ExpandedProjectInputs project(sources,frontendInputs);
    std::map<std::string, FixedVerilogModuleWidthModel> models;
    for(const auto& [name,owners]:project.owners) {
        const auto binding=project.unique(name);
        if(!binding)continue;
        const auto model=fixedVerilogModuleWidthModel(*binding->unit,
            binding->root->view.input(),binding->root->tokens());
        if(model)models.emplace(name,*model);
    }
    for(const auto& [name,owners]:project.owners) {
        const auto binding=project.unique(name);
        if(!binding)continue;
        const auto& unit=*binding->unit;
        const auto parent=models.find(name);
        if(parent==models.end())continue;
        for (const auto& instance : unit.instances) {
            if (instance.hasWildcardConnection ||
                (instance.hasNamedConnections && instance.hasPositionalConnections)) continue;
            const auto child = models.find(instance.target);
            if (child == models.end()) continue;
            const auto targetBinding=project.unique(instance.target);
            if(!targetBinding)continue;
            const auto target=targetBinding->unit;
            std::map<std::string, unsigned> namedCounts;
            for (const auto& connection : instance.namedConnections) ++namedCounts[connection.formal];
            for (const auto& connection : instance.namedConnections) {
                if (!connection.actualConnected || namedCounts[connection.formal] != 1) continue;
                const auto formal = child->second.portWidths.find(connection.formal);
                if (formal == child->second.portWidths.end() || !formal->second) continue;
                std::optional<std::size_t> actual;
                if (connection.actualLocation.file.empty()) {
                    // SystemVerilog shorthand .name binds an actual of the same name.
                    const auto shorthand = parent->second.signalWidths.find(connection.formal);
                    if (shorthand != parent->second.signalWidths.end()) actual = shorthand->second;
                } else {
                    actual = fixedConnectionActualWidth(
                        parent->second, connection.actualLocation);
                }
                if (!actual || *actual == *formal->second) continue;
                emitAtLocation(result, "GJB10157.9.1.1",
                     binding->root->view.report(connection.location.line,connection.location.column),
                     "实例端口位宽不一致：" + instance.name + "." + connection.formal +
                     " 需要 " + std::to_string(*formal->second) + " 位，连接值为 " +
                     std::to_string(*actual) + " 位");
            }
            for (std::size_t index = 0; index < instance.positionalConnections.size() &&
                                        index < target->ports.size(); ++index) {
                const auto& connection = instance.positionalConnections[index];
                if (!connection.actualConnected) continue;
                const auto formal = child->second.portWidths.find(target->ports[index].name);
                if (formal == child->second.portWidths.end() || !formal->second) continue;
                const auto actual = fixedConnectionActualWidth(parent->second, connection.location);
                if (!actual || *actual == *formal->second) continue;
                emitAtLocation(result, "GJB10157.9.1.1",
                     binding->root->view.report(connection.location.line,connection.location.column),
                     "实例位置端口位宽不一致：" + instance.name + "." + target->ports[index].name +
                     " 需要 " + std::to_string(*formal->second) + " 位，连接值为 " +
                     std::to_string(*actual) + " 位");
            }
        }
    }
}

void checkNativeVerilogInoutToUnidirectionalPorts(
    AnalysisResult& result, std::span<const core::SourceFile> sources,
    const FrontendInputMap& frontendInputs) {
    const ExpandedProjectInputs project(sources,frontendInputs);
    for(const auto& [name,owners]:project.owners) {
        const auto binding=project.unique(name);
        if(!binding)continue;
        const auto& parent=*binding->unit;
        const auto& tokens=binding->root->tokens();
        const auto actualNameAt = [&](const core::SourceLocation& location)
            -> std::optional<std::string> {
            if (location.file.empty()) return std::nullopt;
            const auto token = tokenAtLocation(tokens, location);
            if (!token || tokens[*token].kind != parser::HdlTokenKind::Identifier)
                return std::nullopt;
            return tokens[*token].text;
        };
        const auto parentInout = [&](std::string_view name) {
            const auto port = std::ranges::find_if(parent.ports, [&](const auto& candidate) {
                return candidate.name == name;
            });
            return port != parent.ports.end() &&
                   port->direction == parser::PortDirection::Inout;
        };
        for (const auto& instance : parent.instances) {
            const auto targetBinding=project.unique(instance.target);
            if(!targetBinding)continue;
            const auto& target=*targetBinding->unit;
            const auto unidirectional = [](parser::PortDirection direction) {
                return direction == parser::PortDirection::Input ||
                       direction == parser::PortDirection::Output;
            };
            std::map<std::string, unsigned> namedCounts;
            for (const auto& connection : instance.namedConnections)
                ++namedCounts[connection.formal];
            for (const auto& connection : instance.namedConnections) {
                if (!connection.actualConnected || connection.actualExpression ||
                    namedCounts[connection.formal] != 1) continue;
                const auto formal = std::ranges::find_if(target.ports, [&](const auto& port) {
                    return port.name == connection.formal;
                });
                if (formal == target.ports.end() || !unidirectional(formal->direction)) continue;
                auto actual = actualNameAt(connection.actualLocation);
                // SystemVerilog shorthand .name binds the actual with the same name.
                if (!actual && connection.actualLocation.file.empty()) actual = connection.formal;
                if (!actual || !parentInout(*actual)) continue;
                emitAtLocation(result, "GJB10157.7.3.3",
                     binding->root->view.report(connection.location.line,connection.location.column),
                     "双向端口 " + *actual + " 直接连接到单向形式端口 " +
                         instance.name + "." + formal->name);
            }
            for (std::size_t index = 0; index < instance.positionalConnections.size() &&
                                        index < target.ports.size(); ++index) {
                const auto& connection = instance.positionalConnections[index];
                const auto& formal = target.ports[index];
                if (!connection.actualConnected || connection.actualExpression ||
                    !unidirectional(formal.direction)) continue;
                const auto actual = actualNameAt(connection.location);
                if (!actual || !parentInout(*actual)) continue;
                emitAtLocation(result, "GJB10157.7.3.3",
                     binding->root->view.report(connection.location.line,connection.location.column),
                     "双向端口 " + *actual + " 直接连接到单向形式端口 " +
                         instance.name + "." + formal.name);
            }
        }
    }
}

void checkNativeVerilogParameterReuse(AnalysisResult& result,
                                      std::span<const core::SourceFile> sources,
                                      const AnalysisOptions& options,
    const FrontendInputMap& frontendInputs) {
    (void)options;
    const ExpandedProjectInputs project(sources,frontendInputs);
    if(!project.inputsAvailable)return;
    struct Candidate {
        const ExpandedProjectInputs::Root* root;
        std::size_t line;
        std::string name;
        std::string module;
    };
    const auto bareModule=[](std::string name) {
        const auto begin=name.find_first_not_of('\\');
        return begin==std::string::npos?std::string{}:name.substr(begin);
    };
    std::map<std::string,std::size_t> ownerCounts;
    for(const auto& root:project.roots) {
        const auto& toks = root.tokens();
        for(std::size_t at=0;at+1<toks.size();++at) {
            if(toks[at].text!="module")continue;
            auto name=at+1;
            if(toks[name].text=="automatic"||toks[name].text=="static")++name;
            if(name<toks.size()&&toks[name].kind==parser::HdlTokenKind::Identifier)
                ++ownerCounts[bareModule(toks[name].text)];
        }
    }
    std::vector<Candidate> candidates;
    std::set<std::string> unresolvedNames;
    for(const auto& root:project.roots) {
        const auto& toks = root.tokens();
        for(const auto& declaration:
            VerilogNamingDeclarations(root.view.input(),toks,true).collect()) {
            if(declaration.subject!=VerilogNamingSubject::Parameter||
               declaration.normalizedName.empty()||declaration.moduleName.empty())continue;
            const auto& token=toks[declaration.tokenIndex];
            candidates.push_back({&root,token.line,declaration.normalizedName,declaration.moduleName});
            // Unresolved ownership taints this name, without suppressing
            // independent parameter names in unambiguous modules.
            if(ownerCounts[declaration.moduleName]!=1)
                unresolvedNames.insert(declaration.normalizedName);
        }
    }
    // std::map traversal starts at its leftmost node. Preserve source/token
    // order only within an equal module key; duplicate module ownership remains
    // outside the bounded adapter and therefore is not claimed equivalent.
    std::stable_sort(candidates.begin(), candidates.end(), [](const auto& left,
                                                               const auto& right) {
        return left.module < right.module;
    });
    struct FirstOccurrence { std::string module; std::string name; };
    std::map<std::string, FirstOccurrence> seen;
    for (const auto& candidate : candidates) {
        if(unresolvedNames.contains(candidate.name))continue;
        const auto [found, inserted] = seen.emplace(
            candidate.name, FirstOccurrence{candidate.module, candidate.name});
        if (inserted) continue;
        emitAtLocation(result, "GJB10157.5.2.17",
             candidate.root->view.report(candidate.line,1),
             "参数" + candidate.name + "有" + found->second.module + "." +
                 found->second.name + "同名");
    }
}

struct NativeVerilogCommentCounts {
    std::size_t totalLines{0};
    std::size_t commentLines{0};
};

std::optional<std::size_t> nativeWindowsAcpLineLength(std::string_view line) {
    if (std::ranges::all_of(line, [](unsigned char value) { return value < 0x80; }))
        return line.size();
#ifdef _WIN32
    if (line.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return std::nullopt;
    const auto inputSize = static_cast<int>(line.size());
    const auto wideSize = MultiByteToWideChar(CP_UTF8, 0, line.data(), inputSize,
                                               nullptr, 0);
    if (wideSize <= 0) return std::nullopt;
    std::wstring wide(static_cast<std::size_t>(wideSize), L'\0');
    if (MultiByteToWideChar(CP_UTF8, 0, line.data(), inputSize, wide.data(),
                            wideSize) != wideSize)
        return std::nullopt;
    const auto byteSize = WideCharToMultiByte(CP_ACP, 0, wide.data(), wideSize,
                                               nullptr, 0, nullptr, nullptr);
    if (byteSize < 0) return std::nullopt;
    return static_cast<std::size_t>(byteSize);
#else
    return std::nullopt;
#endif
}

void checkNativeVerilogLineLength(AnalysisResult& result,
                                  std::span<const core::SourceFile> sources,
                                  const AnalysisOptions& options,
    const FrontendInputMap& frontendInputs) {
    std::map<std::string, std::vector<const parser::DesignUnitInfo*>> modules;
    for (const auto& unit : result.structure)
        if (unit.kind == parser::DesignUnitKind::VerilogModule)
            modules[unit.name].push_back(&unit);

    std::map<std::filesystem::path, const core::SourceFile*> sourceByPath;
    for (const auto& source : sources) {
        if (source.language() != core::HdlLanguage::Verilog &&
            source.language() != core::HdlLanguage::SystemVerilog) continue;
        const auto preprocessed = projectPreprocess(source,options,frontendInputs);
        if (!preprocessed.issues.empty()) return;
        sourceByPath.emplace(source.path().lexically_normal(), &source);
    }

    constexpr std::size_t threshold = 80;
    for (const auto& [name, definitions] : modules) {
        (void)name;
        if (definitions.size() != 1 || definitions.front() == nullptr) continue;
        const auto found = sourceByPath.find(
            definitions.front()->location.file.lexically_normal());
        if (found == sourceByPath.end()) continue;
#if defined(FPGA_HAS_RUST_KERNEL)
        const auto& rawText = found->second->content();
        const fpga::rust::LongLinesPtr hits(fpga_rust_scan_verilog_long_lines(
            reinterpret_cast<const std::uint8_t*>(rawText.data()), rawText.size(), threshold));
        if (hits && hits->matches && hits->matches_len > 0) {
            std::optional<std::vector<std::string>> strippedLinesCache;
            for (std::size_t idx = 0; idx < hits->matches_len; ++idx) {
                const auto& m = hits->matches[idx];
                if (m.needs_acp_check == 0) {
                    emit(result, "GJB10157.5.1.4", *found->second,
                         static_cast<std::size_t>(m.line), 1, "建议每行字符数小于80个");
                } else {
                    if (!strippedLinesCache) strippedLinesCache = linesOf(codeWithoutComments(*found->second));
                    const auto lineIdx = static_cast<std::size_t>(m.line) - 1;
                    if (lineIdx < strippedLinesCache->size()) {
                        const auto length = nativeWindowsAcpLineLength((*strippedLinesCache)[lineIdx]);
                        if (length && *length >= threshold) {
                            emit(result, "GJB10157.5.1.4", *found->second,
                                 static_cast<std::size_t>(m.line), 1, "建议每行字符数小于80个");
                        }
                    }
                }
            }
        }
#else
        const auto lines = linesOf(codeWithoutComments(*found->second));
        for (std::size_t index = 0; index < lines.size(); ++index) {
            if (lines[index].find_first_not_of(" \t\r") == std::string::npos) continue;
            const auto length = nativeWindowsAcpLineLength(lines[index]);
            if (!length || *length < threshold) continue;
            emit(result, "GJB10157.5.1.4", *found->second, index + 1, 1,
                 "建议每行字符数小于80个");
        }
#endif
    }
}

NativeVerilogCommentCounts nativeVerilogCommentCounts(std::string_view content) {
#if defined(FPGA_HAS_RUST_KERNEL)
    const auto rc = fpga_rust_native_comment_counts(
        reinterpret_cast<const std::uint8_t*>(content.data()), content.size());
    return {static_cast<std::size_t>(rc.total_lines),
            static_cast<std::size_t>(rc.comment_lines)};
#else
    NativeVerilogCommentCounts counts;
    bool inBlockComment = false;
    std::istringstream stream{std::string(content)};
    for (std::string line; std::getline(stream, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        ++counts.totalLines;
        std::string compact;
        compact.reserve(line.size());
        for (const char value : line)
            if (value != ' ' && value != '\t') compact.push_back(value);

        if (inBlockComment) {
            ++counts.commentLines;
            if (compact.find("*/") != std::string::npos) inBlockComment = false;
            continue;
        }
        if (compact.find("//") != std::string::npos ||
            compact.find("--") != std::string::npos) {
            ++counts.commentLines;
            continue;
        }
        const auto open = compact.find("/*");
        if (open == std::string::npos) continue;
        ++counts.commentLines;
        inBlockComment = compact.find("*/") == std::string::npos;
    }
    return counts;
#endif
}

void checkNativeVerilogCommentRatio(AnalysisResult& result,
                                    std::span<const core::SourceFile> sources,
                                    const AnalysisOptions& options,
    const FrontendInputMap& frontendInputs) {
    std::map<std::string, std::size_t> moduleDefinitions;
    std::map<std::string, std::size_t> vhdlDefinitions;
    std::map<std::filesystem::path, std::size_t> modulesPerSource;
    for (const auto& unit : result.structure) {
        if (unit.kind == parser::DesignUnitKind::VerilogModule)
            ++moduleDefinitions[unit.name];
        else if (unit.kind == parser::DesignUnitKind::VhdlEntity)
            ++vhdlDefinitions[lower(unit.name)];
    }
    // The +0x78 map consumes its first root when a key owns more than one.
    // Which duplicate VHDL root wins is not recovered, so do not guess.
    if (std::ranges::any_of(vhdlDefinitions, [](const auto& entry) {
            return entry.second > 1;
        })) return;

    for (const auto& source : sources) {
        if (source.language() != core::HdlLanguage::Verilog &&
            source.language() != core::HdlLanguage::SystemVerilog) continue;
        const auto preprocessed = projectPreprocess(source,options,frontendInputs);
        if (!preprocessed.issues.empty()) return;
    }
    for (const auto& unit : result.structure) {
        if (unit.kind == parser::DesignUnitKind::VerilogModule &&
            moduleDefinitions[unit.name] == 1)
            ++modulesPerSource[unit.location.file.lexically_normal()];
        else if (unit.kind == parser::DesignUnitKind::VhdlEntity &&
                 vhdlDefinitions[lower(unit.name)] == 1)
            ++modulesPerSource[unit.location.file.lexically_normal()];
    }

    std::size_t totalLines = 0;
    std::size_t commentLines = 0;
    for (const auto& source : sources) {
        const auto found = modulesPerSource.find(source.path().lexically_normal());
        if (found == modulesPerSource.end()) continue;
        const auto counts = nativeVerilogCommentCounts(source.content());
        totalLines += counts.totalLines * found->second;
        commentLines += counts.commentLines * found->second;
    }

    if (totalLines == 0) return;
    const auto ratio = static_cast<float>(commentLines) /
                       static_cast<float>(totalLines);
    if (static_cast<double>(ratio) >= 0.2) return;
    emitAtLocation(result, "GJB10157.5.1.8", {{}, 1, 1, 0},
                   "该工程代码注释率小于20%");
}


} // namespace fpga::analysis::eval_internal
