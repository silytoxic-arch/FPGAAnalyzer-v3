#include "parser/semantic_analyzer.h"

#include <algorithm>
#include <cctype>
#include <optional>
#include <set>
#include <string_view>
#include <unordered_set>

namespace fpga::parser {
namespace {

std::string lower(std::string value) {
    std::ranges::transform(value, value.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

bool asciiEqualInsensitive(std::string_view left, std::string_view right) noexcept {
    if (left.size() != right.size()) return false;
    for (std::size_t i = 0; i < left.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(left[i])) !=
            std::tolower(static_cast<unsigned char>(right[i]))) {
            return false;
        }
    }
    return true;
}

bool tokenIs(const HdlToken& token, std::string_view value) {
    return asciiEqualInsensitive(token.text, value);
}

bool verilogKeywordIs(const HdlToken& token, std::string_view value) {
    return token.kind == HdlTokenKind::Identifier && token.text == value;
}

bool sameSignalName(std::string_view left, std::string_view right, bool caseInsensitive) {
    return caseInsensitive ? asciiEqualInsensitive(left, right) : left == right;
}

bool isIgnoredAccessKeyword(const HdlToken& token, bool vhdl) {
    if (vhdl) {
        static const std::unordered_set<std::string> vhdlKeywords{
            "abs", "after", "alias", "all", "and", "architecture", "array", "assert",
            "begin", "block", "body", "buffer", "bus", "case", "component", "configuration",
            "constant", "downto", "else", "elsif", "end", "entity", "event", "exit",
            "falling_edge", "file", "for", "function", "generate", "generic", "group",
            "guarded", "if", "impure", "in", "inertial", "inout", "is", "label", "library",
            "linkage", "literal", "loop", "map", "mod", "nand", "new", "next", "nor", "not",
            "null", "of", "on", "open", "or", "others", "out", "package", "port", "postponed",
            "procedure", "process", "pure", "range", "record", "register", "reject", "rem",
            "report", "return", "rising_edge", "rol", "ror", "select", "severity", "shared",
            "signal", "sla", "sll", "sra", "srl", "subtype", "then", "to", "transport", "type",
            "unaffected", "units", "until", "use", "variable", "wait", "when", "while", "with",
            "xnor", "xor"
        };
        return vhdlKeywords.contains(lower(token.text));
    }
    static const std::unordered_set<std::string> verilogKeywords{
        "always", "always_comb", "always_ff", "always_latch", "assign", "automatic",
        "begin", "bit", "case", "casex", "casez", "default", "do", "else", "end",
        "endcase", "endfunction", "endgenerate", "endmodule", "endtask", "enum",
        "for", "forever", "fork", "function", "generate", "genvar", "if", "initial",
        "inout", "input", "int", "integer", "join", "join_any", "join_none", "localparam",
        "logic", "module", "negedge", "or", "output", "parameter", "posedge", "priority",
        "reg", "repeat", "return", "signed", "static", "task", "unique", "unique0",
        "unsigned", "wait", "while", "wire"
    };
    return verilogKeywords.contains(token.text);
}

bool identifier(const HdlToken& token) { return token.kind == HdlTokenKind::Identifier; }

core::SourceLocation location(const core::SourceFile& source, const HdlToken& token) {
    return {source.path(), token.line, token.column, token.offset};
}

std::optional<std::size_t> skipBalanced(const std::vector<HdlToken>& tokens,
                                        std::size_t open, std::size_t limit,
                                        std::string_view left, std::string_view right) {
    if (open >= limit || tokens[open].text != left) return std::nullopt;
    int depth = 0;
    for (std::size_t i = open; i < limit; ++i) {
        if (tokens[i].text == left) ++depth;
        else if (tokens[i].text == right && --depth == 0) return i + 1;
    }
    return std::nullopt;
}

std::optional<const HdlToken*> simpleIdentifierOperand(
    const std::vector<HdlToken>& tokens, std::size_t begin, std::size_t end) {
    while (begin < end && tokens[begin].text == "(") {
        const auto after = skipBalanced(tokens, begin, end, "(", ")");
        if (!after || *after != end) break;
        ++begin;
        --end;
    }
    if (begin + 1 == end && identifier(tokens[begin])) return &tokens[begin];
    return std::nullopt;
}

std::optional<bool> vhdlBitLiteralAt(const std::vector<HdlToken>& tokens,
                                     std::size_t position, std::size_t limit,
                                     std::size_t& after) {
    if (position + 1 >= limit || tokens[position].text != "'" ||
        tokens[position + 1].kind != HdlTokenKind::Number) return std::nullopt;
    const auto value = lower(tokens[position + 1].text);
    if (value != "0'" && value != "1'") return std::nullopt;
    after = position + 2;
    return value == "1'";
}

struct LegacyVhdlEdge {
    const HdlToken* signal;
    bool rising;
};

std::optional<LegacyVhdlEdge> legacyVhdlEdgeAt(
    const std::vector<HdlToken>& tokens, std::size_t event,
    std::size_t processBegin, std::size_t processEnd) {
    if (event < processBegin + 2 || event >= processEnd ||
        !tokenIs(tokens[event], "event") || tokens[event - 1].text != "'" ||
        !identifier(tokens[event - 2])) return std::nullopt;
    const auto* signal = &tokens[event - 2];

    std::optional<std::size_t> conditionBegin;
    for (std::size_t cursor = event; cursor > processBegin; ) {
        --cursor;
        if (tokenIs(tokens[cursor], "then")) break;
        if (tokenIs(tokens[cursor], "if") || tokenIs(tokens[cursor], "elsif")) {
            conditionBegin = cursor + 1;
            break;
        }
    }
    if (!conditionBegin) return std::nullopt;
    std::size_t conditionEnd = event + 1;
    while (conditionEnd < processEnd && !tokenIs(tokens[conditionEnd], "then")) {
        ++conditionEnd;
    }
    if (conditionEnd >= processEnd) return std::nullopt;
    const bool conjunction = std::ranges::any_of(
        tokens.begin() + static_cast<std::ptrdiff_t>(*conditionBegin),
        tokens.begin() + static_cast<std::ptrdiff_t>(conditionEnd),
        [](const HdlToken& token) { return tokenIs(token, "and"); });
    if (!conjunction) return std::nullopt;

    for (std::size_t token = *conditionBegin; token < conditionEnd; ++token) {
        if (identifier(tokens[token]) &&
            lower(tokens[token].text) == lower(signal->text) &&
            token + 2 < conditionEnd && tokens[token + 1].text == "=") {
            std::size_t afterLiteral = token + 2;
            const auto value = vhdlBitLiteralAt(
                tokens, token + 2, conditionEnd, afterLiteral);
            if (value) return LegacyVhdlEdge{signal, *value};
        }
        std::size_t afterLiteral = token;
        const auto value = vhdlBitLiteralAt(tokens, token, conditionEnd, afterLiteral);
        if (!value || afterLiteral + 1 >= conditionEnd ||
            tokens[afterLiteral].text != "=" ||
            !identifier(tokens[afterLiteral + 1]) ||
            lower(tokens[afterLiteral + 1].text) != lower(signal->text)) continue;
        return LegacyVhdlEdge{signal, *value};
    }
    return std::nullopt;
}

bool resetLike(std::string_view name) {
    const auto folded = lower(std::string(name));
    return folded.find("reset") != std::string::npos || folded.find("rst") != std::string::npos;
}

bool asynchronousControlLike(std::string_view name) {
    const auto folded = lower(std::string(name));
    return resetLike(name) || folded.find("clear") != std::string::npos ||
           folded.find("clr") != std::string::npos ||
           folded.find("preset") != std::string::npos || folded == "set" ||
           folded.starts_with("set_") || folded.ends_with("_set") ||
           folded.find("_set_") != std::string::npos;
}

bool activeHighByName(std::string_view name) {
    const auto folded = lower(std::string(name));
    return !(folded.ends_with("_n") || folded.ends_with("rstn") ||
             folded.ends_with("resetn") || folded.ends_with("reset_n"));
}

std::optional<bool> singleBitLiteralValue(const std::vector<HdlToken>& tokens,
                                          std::size_t position, std::size_t limit,
                                          bool vhdl, std::size_t& after) {
    if (position >= limit) return std::nullopt;
    if (vhdl) {
        if (const auto bit = vhdlBitLiteralAt(tokens, position, limit, after)) return bit;
    }
    if (tokens[position].kind != HdlTokenKind::Number) return std::nullopt;
    auto value = lower(tokens[position].text);
    value.erase(std::remove(value.begin(), value.end(), '_'), value.end());
    after = position + 1;
    if (value == "0" || value == "1'b0" || value == "'b0" || value == "'0" ||
        value == "1'h0" || value == "'h0" || value == "1'd0" || value == "'d0" ||
        value == "1'o0" || value == "'o0") {
        return false;
    }
    if (value == "1" || value == "1'b1" || value == "'b1" || value == "'1" ||
        value == "1'h1" || value == "'h1" || value == "1'd1" || value == "'d1" ||
        value == "1'o1" || value == "'o1") {
        return true;
    }
    return std::nullopt;
}

bool isNumericNonSingleBitLiteral(const HdlToken& token) {
    if (token.kind != HdlTokenKind::Number) return false;
    auto value = lower(token.text);
    value.erase(std::remove(value.begin(), value.end(), '_'), value.end());
    return value != "0" && value != "1" && value != "0'" && value != "1'" &&
           value != "1'b0" && value != "1'b1" && value != "'b0" && value != "'b1" &&
           value != "'0" && value != "'1" && value != "1'h0" && value != "1'h1" &&
           value != "'h0" && value != "'h1" && value != "1'd0" && value != "1'd1" &&
           value != "'d0" && value != "'d1" && value != "1'o0" && value != "1'o1" &&
           value != "'o0" && value != "'o1";
}

// Evaluates a reset-like identifier inside an if/elsif condition range [condBegin, condEnd).
// Returns std::nullopt when the identifier is used in a relational/multi-bit/indexed
// expression (e.g., `rst_cnt < 8'd10` or `rst_vec[0]`) rather than a reset test.
std::optional<bool> resetConditionActiveHigh(const std::vector<HdlToken>& tokens,
                                             std::size_t signal, std::size_t condBegin,
                                             std::size_t condEnd, bool vhdl) {
    if (signal + 1 < condEnd && (tokens[signal + 1].text == "[" ||
        (vhdl && tokens[signal + 1].text == "("))) {
        return std::nullopt;
    }
    // Check comparison on the right: `sig == 0`, `sig != 0`, VHDL `sig = '0'`, `sig /= '0'`.
    if (signal + 1 < condEnd) {
        const auto& next = tokens[signal + 1].text;
        const auto& next2 = signal + 2 < condEnd ? tokens[signal + 2].text : std::string{};
        const auto& next3 = signal + 3 < condEnd ? tokens[signal + 3].text : std::string{};
        if (!vhdl && (next == "<" || next == ">")) {
            return std::nullopt;
        }
        if (vhdl && (next == "<" || next == ">")) {
            return std::nullopt;
        }
        bool isEq = false;
        bool isNeq = false;
        std::size_t rhsPos = signal + 1;
        if (vhdl && next == "=") {
            isEq = true;
            rhsPos = signal + 2;
        } else if (vhdl && next == "/" && next2 == "=") {
            isNeq = true;
            rhsPos = signal + 3;
        } else if (!vhdl && next == "=" && next2 == "=") {
            isEq = true;
            rhsPos = (next3 == "=") ? signal + 4 : signal + 3;
        } else if (!vhdl && next == "!" && next2 == "=") {
            isNeq = true;
            rhsPos = (next3 == "=") ? signal + 4 : signal + 3;
        }
        if (isEq || isNeq) {
            std::size_t after = rhsPos;
            if (const auto bit = singleBitLiteralValue(tokens, rhsPos, condEnd, vhdl, after)) {
                return isEq ? *bit : !*bit;
            }
            if (rhsPos < condEnd && isNumericNonSingleBitLiteral(tokens[rhsPos])) {
                return std::nullopt;
            }
            return activeHighByName(tokens[signal].text);
        }
    }
    // Check Yoda comparison on the left: `1'b0 == sig`, `'0' = sig`, `1'b0 != sig`.
    if (signal > condBegin + 1) {
        const auto& prev = tokens[signal - 1].text;
        const auto& prev2 = signal >= condBegin + 2 ? tokens[signal - 2].text : std::string{};
        if (prev == "<" || prev == ">") return std::nullopt;
        bool isEq = false;
        bool isNeq = false;
        std::size_t lhsEnd = signal;
        if (vhdl && prev == "=" && prev2 != "/" && prev2 != "<" && prev2 != ">") {
            isEq = true;
            lhsEnd = signal - 1;
        } else if (vhdl && prev == "=" && prev2 == "/") {
            isNeq = true;
            lhsEnd = signal - 2;
        } else if (!vhdl && prev == "=" && prev2 == "=") {
            const bool triple = signal >= condBegin + 3 && tokens[signal - 3].text == "=";
            const bool neqTriple = signal >= condBegin + 3 && tokens[signal - 3].text == "!";
            if (neqTriple) { isNeq = true; lhsEnd = signal - 3; }
            else { isEq = true; lhsEnd = triple ? signal - 3 : signal - 2; }
        } else if (!vhdl && prev == "=" && prev2 == "!") {
            isNeq = true;
            lhsEnd = signal - 2;
        } else if (prev == "=" && (prev2 == "<" || prev2 == ">")) {
            return std::nullopt;
        }
        if (isEq || isNeq) {
            if (vhdl && lhsEnd >= condBegin + 2 && tokens[lhsEnd - 2].text == "'") {
                std::size_t after = lhsEnd - 2;
                if (const auto bit = singleBitLiteralValue(tokens, lhsEnd - 2, lhsEnd, true, after)) {
                    return isEq ? *bit : !*bit;
                }
            } else if (lhsEnd > condBegin) {
                std::size_t after = lhsEnd - 1;
                if (const auto bit = singleBitLiteralValue(tokens, lhsEnd - 1, lhsEnd, vhdl, after)) {
                    return isEq ? *bit : !*bit;
                }
                if (isNumericNonSingleBitLiteral(tokens[lhsEnd - 1])) {
                    return std::nullopt;
                }
            }
            return activeHighByName(tokens[signal].text);
        }
    }
    // Check unary negation immediately preceding the signal (skipping enclosing `(`).
    std::size_t prefix = signal;
    while (prefix > condBegin && tokens[prefix - 1].text == "(") --prefix;
    if (prefix > condBegin) {
        const auto& op = tokens[prefix - 1];
        if (!vhdl && (op.text == "!" || op.text == "~")) return false;
        if (vhdl && tokenIs(op, "not")) return false;
    }
    return true;
}

void addClock(std::vector<ClockInfo>& clocks, std::string signal, bool rising,
              const core::SourceLocation& sourceLocation, bool caseInsensitive) {
    if (std::ranges::none_of(clocks, [&](const ClockInfo& clock) {
            return sameSignalName(clock.signal, signal, caseInsensitive) &&
                   clock.risingEdge == rising;
        })) clocks.push_back({std::move(signal), rising, sourceLocation});
}

void addReset(std::vector<ResetInfo>& resets, std::string signal, bool activeHigh,
              bool asynchronous, const core::SourceLocation& sourceLocation,
              bool caseInsensitive) {
    const auto found = std::ranges::find_if(resets, [&](const ResetInfo& reset) {
        return sameSignalName(reset.signal, signal, caseInsensitive);
    });
    if (found == resets.end()) {
        ResetInfo reset;
        reset.signal = std::move(signal);
        reset.activeHigh = activeHigh;
        reset.asynchronous = asynchronous;
        reset.location = sourceLocation;
        reset.synchronousObserved = !asynchronous;
        reset.asynchronousObserved = asynchronous;
        reset.activeHighObserved = activeHigh;
        reset.activeLowObserved = !activeHigh;
        resets.push_back(std::move(reset));
    } else {
        const bool polarityConflict = (activeHigh && found->activeLowObserved) ||
                                      (!activeHigh && found->activeHighObserved);
        found->synchronousObserved = found->synchronousObserved || !asynchronous;
        found->asynchronousObserved = found->asynchronousObserved || asynchronous;
        found->activeHighObserved = found->activeHighObserved || activeHigh;
        found->activeLowObserved = found->activeLowObserved || !activeHigh;
        if (asynchronous) {
            found->asynchronous = true;
            found->activeHigh = activeHigh;
        }
        if (asynchronous || polarityConflict) found->location = sourceLocation;
    }
}

void addProcessReset(std::vector<ProcessResetInfo>& resets, std::string signal,
                     bool activeHigh, bool asynchronous,
                     const core::SourceLocation& sourceLocation,
                     bool caseInsensitive) {
    const auto found = std::ranges::find_if(resets, [&](const ProcessResetInfo& reset) {
        return sameSignalName(reset.signal, signal, caseInsensitive);
    });
    if (found == resets.end()) {
        resets.push_back({std::move(signal), activeHigh, asynchronous, sourceLocation});
    } else if (asynchronous) {
        found->asynchronous = true;
        found->activeHigh = activeHigh;
        found->location = sourceLocation;
    }
}

std::optional<std::size_t> assignmentAfter(const std::vector<HdlToken>& tokens,
                                           std::size_t target, std::size_t limit,
                                           bool vhdl) {
    std::size_t position = target + 1;
    while (position < limit && tokens[position].text == "[") {
        const auto after = skipBalanced(tokens, position, limit, "[", "]");
        if (!after) return std::nullopt;
        position = *after;
    }
    if (position + 1 < limit &&
        ((tokens[position].text == "<" && tokens[position + 1].text == "=") ||
         (vhdl && tokens[position].text == ":" && tokens[position + 1].text == "="))) {
        return position + 2;
    }
    if (!vhdl && position < limit && tokens[position].text == "=" &&
        (position + 1 >= limit || tokens[position + 1].text != "=") &&
        (position == 0 || tokens[position - 1].text != "=")) return position + 1;
    return std::nullopt;
}

struct ProcessAccesses {
    std::vector<std::string> reads;
    std::vector<std::string> writes;
    std::vector<std::string> indexedSignals;
    std::vector<RegisterTransferInfo> directTransfers;
    std::vector<ShiftSynchronizerTransferInfo> shiftSynchronizers;
    std::vector<std::string> complexReads;
};

ProcessAccesses
processAccesses(const core::SourceFile& source, const std::vector<HdlToken>& tokens,
                std::size_t begin, std::size_t end, bool vhdl) {
    std::set<std::string> reads;
    std::set<std::string> writes;
    std::set<std::string> indexedSignals;
    std::unordered_set<std::size_t> targets;
    std::unordered_set<std::size_t> directSources;
    std::vector<RegisterTransferInfo> directTransfers;
    std::vector<ShiftSynchronizerTransferInfo> shiftSynchronizers;
    for (std::size_t i = begin; i < end; ++i) {
        if (identifier(tokens[i]) && i + 1 < end && tokens[i + 1].text == "[") {
            indexedSignals.insert(tokens[i].text);
        }
        if (!identifier(tokens[i])) continue;
        const auto assignment = assignmentAfter(tokens, i, end, vhdl);
        if (!assignment) continue;
        writes.insert(tokens[i].text);
        targets.insert(i);
        const auto rhs = *assignment;
        if (rhs + 1 < end && identifier(tokens[rhs]) &&
            tokens[rhs + 1].text == ";") {
            directSources.insert(rhs);
            directTransfers.push_back({tokens[i].text, tokens[rhs].text});
            continue;
        }
        // Recognize standard Verilog 2+ stage shift-register synchronizer:
        //   sync_ff <= {sync_ff[0], async_in};
        //   sync_ff <= {sync_ff[N-2:0], async_in};
        if (!vhdl && rhs < end && tokens[rhs].text == "{") {
            if (const auto afterBrace = skipBalanced(tokens, rhs, end, "{", "}")) {
                if (*afterBrace < end && tokens[*afterBrace].text == ";") {
                    // Find top-level comma separating shifted stages and scalar source.
                    std::size_t comma = end;
                    int nest = 0;
                    int commaCount = 0;
                    for (std::size_t k = rhs + 1; k + 1 < *afterBrace; ++k) {
                        if (tokens[k].text == "(" || tokens[k].text == "[" || tokens[k].text == "{") ++nest;
                        else if (tokens[k].text == ")" || tokens[k].text == "]" || tokens[k].text == "}") --nest;
                        else if (tokens[k].text == "," && nest == 0) {
                            comma = k;
                            ++commaCount;
                        }
                    }
                    if (commaCount == 1 && comma + 3 == *afterBrace &&
                        identifier(tokens[comma + 1]) &&
                        rhs + 2 < comma && identifier(tokens[rhs + 1]) &&
                        tokens[rhs + 1].text == tokens[i].text &&
                        tokens[rhs + 2].text == "[") {
                        if (const auto afterIdx = skipBalanced(tokens, rhs + 2, comma, "[", "]");
                            afterIdx && *afterIdx == comma) {
                            directSources.insert(comma + 1);
                            shiftSynchronizers.push_back(
                                {tokens[i].text, tokens[comma + 1].text, location(source, tokens[i])});
                        }
                    }
                }
            }
        }
    }
    std::set<std::string> complexReads;
    for (std::size_t i = begin; i < end; ++i) {
        if (!identifier(tokens[i]) || targets.contains(i) ||
            isIgnoredAccessKeyword(tokens[i], vhdl)) continue;
        reads.insert(tokens[i].text);
        if (!directSources.contains(i)) complexReads.insert(tokens[i].text);
    }
    return {{reads.begin(), reads.end()}, {writes.begin(), writes.end()},
            {indexedSignals.begin(), indexedSignals.end()},
            std::move(directTransfers), std::move(shiftSynchronizers),
            {complexReads.begin(), complexReads.end()}};
}

std::vector<std::string> verilogScalarSignals(
    const std::vector<HdlToken>& tokens, std::size_t begin, std::size_t end) {
    std::set<std::string> signals;
    for (std::size_t token = begin; token < end; ++token) {
        if (!verilogKeywordIs(tokens[token], "logic") && !verilogKeywordIs(tokens[token], "reg") &&
            !verilogKeywordIs(tokens[token], "wire") && !verilogKeywordIs(tokens[token], "bit")) continue;
        std::size_t statementEnd = token + 1;
        bool hasRange = false;
        while (statementEnd < end && tokens[statementEnd].text != ";") {
            hasRange = hasRange || tokens[statementEnd].text == "[";
            ++statementEnd;
        }
        if (hasRange || statementEnd >= end) {
            token = statementEnd;
            continue;
        }
        bool initializer = false;
        for (std::size_t name = token + 1; name < statementEnd; ++name) {
            if (tokens[name].text == ",") { initializer = false; continue; }
            if (tokens[name].text == "=") { initializer = true; continue; }
            if (initializer || !identifier(tokens[name]) ||
                verilogKeywordIs(tokens[name], "signed") ||
                verilogKeywordIs(tokens[name], "unsigned") ||
                verilogKeywordIs(tokens[name], "automatic") ||
                verilogKeywordIs(tokens[name], "static")) continue;
            signals.insert(tokens[name].text);
        }
        token = statementEnd;
    }
    return {signals.begin(), signals.end()};
}

std::vector<std::string> vhdlScalarSignals(
    const std::vector<HdlToken>& tokens, std::size_t begin, std::size_t end) {
    std::set<std::string> signals;
    for (std::size_t token = begin; token < end; ++token) {
        if (!tokenIs(tokens[token], "signal")) continue;
        std::size_t colon = token + 1;
        while (colon < end && tokens[colon].text != ":" &&
               tokens[colon].text != ";") ++colon;
        if (colon >= end || tokens[colon].text != ":") continue;
        std::size_t statementEnd = colon + 1;
        bool hasRange = false;
        while (statementEnd < end && tokens[statementEnd].text != ";") {
            hasRange = hasRange || tokens[statementEnd].text == "(";
            ++statementEnd;
        }
        if (colon + 1 >= statementEnd || hasRange ||
            (!tokenIs(tokens[colon + 1], "std_logic") &&
             !tokenIs(tokens[colon + 1], "bit") &&
             !tokenIs(tokens[colon + 1], "boolean"))) continue;
        for (std::size_t name = token + 1; name < colon; ++name) {
            if (identifier(tokens[name])) signals.insert(lower(tokens[name].text));
        }
        token = statementEnd;
    }
    return {signals.begin(), signals.end()};
}

std::size_t verilogStatementEnd(const std::vector<HdlToken>& tokens, std::size_t statement,
                                std::size_t limit, int depth = 0) {
    if (statement >= limit || depth > 64) return statement;
    if ((verilogKeywordIs(tokens[statement], "unique") ||
         verilogKeywordIs(tokens[statement], "unique0") ||
         verilogKeywordIs(tokens[statement], "priority")) && statement + 1 < limit) {
        return verilogStatementEnd(tokens, statement + 1, limit, depth + 1);
    }
    if (verilogKeywordIs(tokens[statement], "begin")) {
        int nesting = 0;
        for (std::size_t i = statement; i < limit; ++i) {
            if (verilogKeywordIs(tokens[i], "begin")) ++nesting;
            else if (verilogKeywordIs(tokens[i], "end") && --nesting == 0) {
                std::size_t after = i + 1;
                if (after + 1 < limit && tokens[after].text == ":" && identifier(tokens[after + 1])) {
                    after += 2;
                }
                return after;
            }
        }
        return limit;
    }
    if (verilogKeywordIs(tokens[statement], "if")) {
        std::size_t cursor = statement + 1;
        if (cursor < limit && tokens[cursor].text == "(") {
            const auto afterCond = skipBalanced(tokens, cursor, limit, "(", ")");
            if (!afterCond) return limit;
            cursor = *afterCond;
        }
        cursor = verilogStatementEnd(tokens, cursor, limit, depth + 1);
        if (cursor < limit && verilogKeywordIs(tokens[cursor], "else")) {
            cursor = verilogStatementEnd(tokens, cursor + 1, limit, depth + 1);
        }
        return cursor;
    }
    if (verilogKeywordIs(tokens[statement], "case") ||
        verilogKeywordIs(tokens[statement], "casex") ||
        verilogKeywordIs(tokens[statement], "casez")) {
        int nesting = 0;
        for (std::size_t i = statement; i < limit; ++i) {
            if (verilogKeywordIs(tokens[i], "case") ||
                verilogKeywordIs(tokens[i], "casex") ||
                verilogKeywordIs(tokens[i], "casez")) ++nesting;
            else if (verilogKeywordIs(tokens[i], "endcase") && --nesting == 0) return i + 1;
        }
        return limit;
    }
    if (verilogKeywordIs(tokens[statement], "for") ||
        verilogKeywordIs(tokens[statement], "while") ||
        verilogKeywordIs(tokens[statement], "repeat")) {
        std::size_t cursor = statement + 1;
        if (cursor < limit && tokens[cursor].text == "(") {
            const auto afterHeader = skipBalanced(tokens, cursor, limit, "(", ")");
            if (!afterHeader) return limit;
            cursor = *afterHeader;
        }
        return verilogStatementEnd(tokens, cursor, limit, depth + 1);
    }
    if (verilogKeywordIs(tokens[statement], "forever")) {
        return verilogStatementEnd(tokens, statement + 1, limit, depth + 1);
    }
    if (verilogKeywordIs(tokens[statement], "fork")) {
        int nesting = 0;
        for (std::size_t i = statement; i < limit; ++i) {
            if (verilogKeywordIs(tokens[i], "fork")) ++nesting;
            else if ((verilogKeywordIs(tokens[i], "join") ||
                      verilogKeywordIs(tokens[i], "join_any") ||
                      verilogKeywordIs(tokens[i], "join_none")) && --nesting == 0) return i + 1;
        }
        return limit;
    }
    while (statement < limit && tokens[statement].text != ";") ++statement;
    return statement < limit ? statement + 1 : statement;
}

std::vector<UnitTimingInfo> verilogTiming(const core::SourceFile& source) {
    const auto tokensPtr = tokenizeView(source);
    const auto& tokens = *tokensPtr;
    std::vector<UnitTimingInfo> result;
    for (std::size_t module = 0; module + 1 < tokens.size(); ++module) {
        if (!verilogKeywordIs(tokens[module], "module") || !identifier(tokens[module + 1])) continue;
        std::size_t end = module + 2;
        while (end < tokens.size() && !verilogKeywordIs(tokens[end], "endmodule")) ++end;
        std::size_t body = module + 2;
        int parentheses = 0;
        for (; body < end; ++body) {
            if (tokens[body].text == "(") ++parentheses;
            else if (tokens[body].text == ")") --parentheses;
            else if (tokens[body].text == ";" && parentheses == 0) { ++body; break; }
        }
        UnitTimingInfo unit{tokens[module + 1].text, DesignUnitKind::VerilogModule,
                            {}, {}, {}, verilogScalarSignals(tokens, body, end)};
        for (std::size_t i = module + 2; i < end; ++i) {
            if (!verilogKeywordIs(tokens[i], "always") && !verilogKeywordIs(tokens[i], "always_ff")) continue;
            std::size_t sensitivity = i + 1;
            if (sensitivity >= end || tokens[sensitivity].text != "@") continue;
            ++sensitivity;
            if (sensitivity >= end || tokens[sensitivity].text != "(") continue;
            const auto after = skipBalanced(tokens, sensitivity, end, "(", ")");
            if (!after) continue;

            struct EdgeEvent { const HdlToken* signal; bool rising; };
            std::vector<EdgeEvent> events;
            for (std::size_t event = sensitivity + 1; event + 1 < *after; ++event) {
                if (!verilogKeywordIs(tokens[event], "posedge") &&
                    !verilogKeywordIs(tokens[event], "negedge")) continue;
                const HdlToken* signal = nullptr;
                if (identifier(tokens[event + 1])) {
                    const auto following = event + 2;
                    if (following >= *after || tokens[following].text == ")" ||
                        tokens[following].text == "," || verilogKeywordIs(tokens[following], "or")) {
                        signal = &tokens[event + 1];
                    }
                } else if (tokens[event + 1].text == "(") {
                    const auto afterOperand = skipBalanced(
                        tokens, event + 1, *after, "(", ")");
                    if (afterOperand) {
                        const auto simple = simpleIdentifierOperand(
                            tokens, event + 2, *afterOperand - 1);
                        if (simple) signal = *simple;
                    }
                }
                if (signal) events.push_back(
                    {signal, verilogKeywordIs(tokens[event], "posedge")});
            }
            if (events.empty()) continue;
            const auto processEnd = verilogStatementEnd(tokens, *after, end);

            // Structurally identify asynchronous control edge signals from the
            // top-level `if` / `else if` chain inside a multi-edge process body,
            // independent of signal naming conventions (e.g., `net_x`, `flush_n`, `path`).
            std::unordered_set<std::string> structuralAsyncResets;
            if (events.size() > 1) {
                auto stmt = *after;
                if (stmt < processEnd && verilogKeywordIs(tokens[stmt], "begin")) {
                    ++stmt;
                    if (stmt + 1 < processEnd && tokens[stmt].text == ":" &&
                        identifier(tokens[stmt + 1])) {
                        stmt += 2;
                    }
                }
                std::size_t chain = stmt;
                while (chain + 2 < processEnd && verilogKeywordIs(tokens[chain], "if") &&
                       tokens[chain + 1].text == "(") {
                    const auto afterIfCond = skipBalanced(tokens, chain + 1, processEnd, "(", ")");
                    if (!afterIfCond) break;
                    std::size_t cBegin = chain + 2;
                    std::size_t cEnd = *afterIfCond - 1;
                    while (cBegin < cEnd && tokens[cBegin].text == "(") {
                        const auto inner = skipBalanced(tokens, cBegin, cEnd, "(", ")");
                        if (!inner || *inner != cEnd) break;
                        ++cBegin;
                        --cEnd;
                    }
                    std::optional<std::pair<std::string, bool>> tested;
                    if (cBegin + 1 == cEnd && identifier(tokens[cBegin])) {
                        tested = std::pair{tokens[cBegin].text, true};
                    } else if (cBegin + 2 == cEnd &&
                               (tokens[cBegin].text == "!" || tokens[cBegin].text == "~") &&
                               identifier(tokens[cBegin + 1])) {
                        tested = std::pair{tokens[cBegin + 1].text, false};
                    } else if (cBegin + 3 == cEnd &&
                               (tokens[cBegin + 1].text == "==" || tokens[cBegin + 1].text == "!=")) {
                        const bool isEq = tokens[cBegin + 1].text == "==";
                        std::size_t tmpAfter = 0;
                        if (identifier(tokens[cBegin])) {
                            if (const auto bit = singleBitLiteralValue(tokens, cBegin + 2, cEnd, false, tmpAfter)) {
                                tested = std::pair{tokens[cBegin].text, isEq ? *bit : !*bit};
                            }
                        } else if (identifier(tokens[cBegin + 2])) {
                            if (const auto bit = singleBitLiteralValue(tokens, cBegin, cBegin + 1, false, tmpAfter)) {
                                tested = std::pair{tokens[cBegin + 2].text, isEq ? *bit : !*bit};
                            }
                        }
                    } else if (cBegin + 4 == cEnd &&
                               ((tokens[cBegin + 1].text == "=" && tokens[cBegin + 2].text == "=") ||
                                (tokens[cBegin + 1].text == "!" && tokens[cBegin + 2].text == "="))) {
                        const bool isEq = tokens[cBegin + 1].text == "=";
                        std::size_t tmpAfter = 0;
                        if (identifier(tokens[cBegin])) {
                            if (const auto bit = singleBitLiteralValue(tokens, cBegin + 3, cEnd, false, tmpAfter)) {
                                tested = std::pair{tokens[cBegin].text, isEq ? *bit : !*bit};
                            }
                        } else if (identifier(tokens[cBegin + 3])) {
                            if (const auto bit = singleBitLiteralValue(tokens, cBegin, cBegin + 1, false, tmpAfter)) {
                                tested = std::pair{tokens[cBegin + 3].text, isEq ? *bit : !*bit};
                            }
                        }
                    }
                    const auto thenEnd = verilogStatementEnd(tokens, *afterIfCond, processEnd);
                    if (tested) {
                        for (const auto& ev : events) {
                            if (ev.signal->text == tested->first && ev.rising == tested->second) {
                                structuralAsyncResets.insert(ev.signal->text);
                                break;
                            }
                        }
                    }
                    if (thenEnd < processEnd && verilogKeywordIs(tokens[thenEnd], "else") &&
                        thenEnd + 1 < processEnd && verilogKeywordIs(tokens[thenEnd + 1], "if")) {
                        chain = thenEnd + 1;
                    } else {
                        break;
                    }
                }
            }

            bool foundClock = false;
            const EdgeEvent* primaryClock = nullptr;
            std::vector<ProcessResetInfo> processResets;
            std::vector<ClockInfo> processClocks;
            for (const auto& event : events) {
                const bool isStructAsync = structuralAsyncResets.contains(event.signal->text);
                if (isStructAsync ||
                    (structuralAsyncResets.empty() &&
                     (resetLike(event.signal->text) ||
                      (events.size() > 1 && asynchronousControlLike(event.signal->text))))) {
                    addReset(unit.resets, event.signal->text, event.rising, true,
                             location(source, *event.signal), false);
                    addProcessReset(processResets, event.signal->text, event.rising, true,
                                    location(source, *event.signal), false);
                } else {
                    foundClock = true;
                    if (!primaryClock) primaryClock = &event;
                    addClock(unit.clocks, event.signal->text, event.rising,
                             location(source, *event.signal), false);
                    addClock(processClocks, event.signal->text, event.rising,
                             location(source, *event.signal), false);
                }
            }
            if (!foundClock) {
                primaryClock = &events.front();
                addClock(unit.clocks, events.front().signal->text, events.front().rising,
                         location(source, *events.front().signal), false);
                addClock(processClocks, events.front().signal->text, events.front().rising,
                         location(source, *events.front().signal), false);
            }

            auto accesses = processAccesses(source, tokens, *after, processEnd, false);
            std::unordered_set<std::string> writtenSignals(
                accesses.writes.begin(), accesses.writes.end());
            // Only extract reset controls from if-conditions, never from assignment targets
            // or arithmetic/counter registers (e.g., `rst_cnt <= rst_cnt + 1`).
            for (std::size_t token = *after; token + 1 < processEnd; ++token) {
                if (!verilogKeywordIs(tokens[token], "if") ||
                    tokens[token + 1].text != "(") continue;
                const auto afterCond = skipBalanced(tokens, token + 1, processEnd, "(", ")");
                if (!afterCond) continue;
                const std::size_t condBegin = token + 2;
                const std::size_t condEnd = *afterCond - 1;
                for (std::size_t c = condBegin; c < condEnd; ++c) {
                    if (!identifier(tokens[c]) || !resetLike(tokens[c].text)) continue;
                    const auto event = std::ranges::find_if(events, [&](const EdgeEvent& candidate) {
                        return candidate.signal->text == tokens[c].text;
                    });
                    const bool asynchronous = event != events.end();
                    if (!asynchronous && writtenSignals.contains(tokens[c].text)) continue;
                    const auto polarity = asynchronous
                        ? std::optional<bool>{event->rising}
                        : resetConditionActiveHigh(tokens, c, condBegin, condEnd, false);
                    if (!polarity) continue;
                    addReset(unit.resets, tokens[c].text, *polarity,
                             asynchronous, location(source, tokens[c]), false);
                    addProcessReset(processResets, tokens[c].text, *polarity,
                             asynchronous, location(source, tokens[c]), false);
                }
                token = *afterCond - 1;
            }
            if (primaryClock) {
                unit.sequentialProcesses.push_back({primaryClock->signal->text,
                    primaryClock->rising, location(source, *primaryClock->signal),
                    std::move(accesses.reads), std::move(accesses.writes),
                    std::move(accesses.indexedSignals), std::move(processResets),
                    std::move(processClocks), std::move(accesses.directTransfers),
                    std::move(accesses.shiftSynchronizers),
                    std::move(accesses.complexReads)});
            }
            i = processEnd > i ? processEnd - 1 : i;
        }
        result.push_back(std::move(unit));
        module = end;
    }
    return result;
}

std::size_t findVhdlArchitectureEnd(const std::vector<HdlToken>& tokens,
                                    std::size_t start, std::string_view archName) {
    int nestedBlocks = 0;
    for (std::size_t i = start; i < tokens.size(); ++i) {
        if (tokenIs(tokens[i], "end")) {
            if (i + 1 < tokens.size() &&
                (tokenIs(tokens[i + 1], "if") || tokenIs(tokens[i + 1], "case") ||
                 tokenIs(tokens[i + 1], "loop") || tokenIs(tokens[i + 1], "process") ||
                 tokenIs(tokens[i + 1], "generate") || tokenIs(tokens[i + 1], "block") ||
                 tokenIs(tokens[i + 1], "component") || tokenIs(tokens[i + 1], "record") ||
                 tokenIs(tokens[i + 1], "function") || tokenIs(tokens[i + 1], "procedure") ||
                 tokenIs(tokens[i + 1], "package"))) {
                if (nestedBlocks > 0) --nestedBlocks;
                ++i;
                continue;
            }
            if (i + 1 < tokens.size() &&
                (tokenIs(tokens[i + 1], "architecture") ||
                 tokenIs(tokens[i + 1], lower(std::string(archName))))) {
                return i;
            }
            if (nestedBlocks == 0 && i + 1 < tokens.size() && tokens[i + 1].text == ";") {
                return i;
            }
            if (nestedBlocks > 0) --nestedBlocks;
            continue;
        }
        if (tokenIs(tokens[i], "function") || tokenIs(tokens[i], "procedure")) {
            int parenDepth = 0;
            for (std::size_t j = i + 1; j < tokens.size(); ++j) {
                if (tokens[j].text == "(") ++parenDepth;
                else if (tokens[j].text == ")" && parenDepth > 0) --parenDepth;
                else if (parenDepth == 0 && tokenIs(tokens[j], "is")) {
                    ++nestedBlocks;
                    break;
                } else if (parenDepth == 0 && tokens[j].text == ";") {
                    break;
                }
            }
            continue;
        }
        if (tokenIs(tokens[i], "process") || tokenIs(tokens[i], "component") ||
            tokenIs(tokens[i], "record") || tokenIs(tokens[i], "block") ||
            tokenIs(tokens[i], "generate") || tokenIs(tokens[i], "if") ||
            tokenIs(tokens[i], "case") || tokenIs(tokens[i], "loop") ||
            tokenIs(tokens[i], "package")) {
            ++nestedBlocks;
        }
    }
    return tokens.size();
}

std::vector<UnitTimingInfo> vhdlTiming(const core::SourceFile& source) {
    const auto tokensPtr = tokenizeView(source);
    const auto& tokens = *tokensPtr;
    std::vector<UnitTimingInfo> result;
    for (std::size_t architecture = 0; architecture + 4 < tokens.size(); ++architecture) {
        if (!tokenIs(tokens[architecture], "architecture") ||
            !tokenIs(tokens[architecture + 2], "of") || !identifier(tokens[architecture + 3])) continue;
        const std::size_t end = findVhdlArchitectureEnd(
            tokens, architecture + 4, tokens[architecture + 1].text);
        std::size_t architectureBody = architecture + 4;
        while (architectureBody < end && !tokenIs(tokens[architectureBody], "begin")) {
            ++architectureBody;
        }
        UnitTimingInfo unit{tokens[architecture + 3].text, DesignUnitKind::VhdlEntity,
                            {}, {}, {},
                            vhdlScalarSignals(tokens, architecture + 4, architectureBody)};
        for (std::size_t process = architecture + 4; process < end; ++process) {
            if (!tokenIs(tokens[process], "process")) continue;
            std::size_t processEnd = process + 1;
            while (processEnd + 1 < end &&
                   !(tokenIs(tokens[processEnd], "end") &&
                     tokenIs(tokens[processEnd + 1], "process"))) ++processEnd;
            if (processEnd + 1 < end) processEnd += 2;

            std::set<std::string> sensitivitySignals;
            std::vector<const HdlToken*> sensitivityResets;
            std::size_t sensitivity = process + 1;
            std::optional<std::size_t> after;
            if (sensitivity < processEnd && tokens[sensitivity].text == "(") {
                after = skipBalanced(tokens, sensitivity, processEnd, "(", ")");
                if (after) {
                    for (std::size_t token = sensitivity + 1; token + 1 < *after; ++token) {
                        if (!identifier(tokens[token])) continue;
                        sensitivitySignals.insert(lower(tokens[token].text));
                        if (asynchronousControlLike(tokens[token].text) &&
                            std::ranges::none_of(sensitivityResets, [&](const HdlToken* existing) {
                                return lower(existing->text) == lower(tokens[token].text);
                            })) {
                            sensitivityResets.push_back(&tokens[token]);
                        }
                    }
                }
            }
            bool foundClock = false;
            const HdlToken* primaryClock = nullptr;
            bool primaryRising = true;
            std::vector<ClockInfo> processClocks;
            for (std::size_t token = after.value_or(process + 1);
                 token + 2 < processEnd; ++token) {
                if ((!tokenIs(tokens[token], "rising_edge") &&
                     !tokenIs(tokens[token], "falling_edge")) ||
                    tokens[token + 1].text != "(") continue;
                const auto afterOperand = skipBalanced(
                    tokens, token + 1, processEnd, "(", ")");
                if (!afterOperand) continue;
                const auto clock = simpleIdentifierOperand(
                    tokens, token + 2, *afterOperand - 1);
                if (!clock) continue;
                foundClock = true;
                if (!primaryClock) {
                    primaryClock = *clock;
                    primaryRising = tokenIs(tokens[token], "rising_edge");
                }
                addClock(unit.clocks, (*clock)->text,
                         tokenIs(tokens[token], "rising_edge"), location(source, **clock), true);
                addClock(processClocks, (*clock)->text,
                         tokenIs(tokens[token], "rising_edge"), location(source, **clock), true);
            }
            for (std::size_t token = after.value_or(process + 1);
                 token < processEnd; ++token) {
                const auto edge = legacyVhdlEdgeAt(
                    tokens, token, after.value_or(process + 1), processEnd);
                if (!edge) continue;
                foundClock = true;
                if (!primaryClock) {
                    primaryClock = edge->signal;
                    primaryRising = edge->rising;
                }
                addClock(unit.clocks, edge->signal->text, edge->rising,
                         location(source, *edge->signal), true);
                addClock(processClocks, edge->signal->text, edge->rising,
                         location(source, *edge->signal), true);
            }
            if (foundClock) {
                auto accesses = processAccesses(
                    source, tokens, after.value_or(process + 1), processEnd, true);
                std::unordered_set<std::string> writtenSignals;
                for (const auto& w : accesses.writes) writtenSignals.insert(lower(w));
                std::vector<ProcessResetInfo> processResets;
                for (std::size_t token = after.value_or(process + 1);
                     token < processEnd; ++token) {
                    if (!tokenIs(tokens[token], "if") && !tokenIs(tokens[token], "elsif")) continue;
                    std::size_t condEnd = token + 1;
                    while (condEnd < processEnd && !tokenIs(tokens[condEnd], "then")) ++condEnd;
                    if (condEnd >= processEnd) break;
                    const std::size_t condBegin = token + 1;
                    for (std::size_t c = condBegin; c < condEnd; ++c) {
                        if (!identifier(tokens[c]) ||
                            !asynchronousControlLike(tokens[c].text)) continue;
                        const bool asynchronous = sensitivitySignals.contains(lower(tokens[c].text));
                        if (!asynchronous && writtenSignals.contains(lower(tokens[c].text))) continue;
                        const auto polarity = resetConditionActiveHigh(
                            tokens, c, condBegin, condEnd, true);
                        if (!polarity) continue;
                        addReset(unit.resets, tokens[c].text, *polarity,
                                 asynchronous, location(source, tokens[c]), true);
                        addProcessReset(processResets, tokens[c].text, *polarity,
                                 asynchronous, location(source, tokens[c]), true);
                    }
                    token = condEnd;
                }
                for (const auto* reset : sensitivityResets) {
                    const auto explicitCondition = std::ranges::find_if(
                        processResets, [&](const ProcessResetInfo& candidate) {
                            return lower(candidate.signal) == lower(reset->text);
                        });
                    if (explicitCondition != processResets.end()) continue;
                    const bool activeHigh = activeHighByName(reset->text);
                    addReset(unit.resets, reset->text, activeHigh, true,
                             location(source, *reset), true);
                    addProcessReset(processResets, reset->text, activeHigh, true,
                                    location(source, *reset), true);
                }
                unit.sequentialProcesses.push_back({primaryClock->text, primaryRising,
                    location(source, *primaryClock), std::move(accesses.reads),
                    std::move(accesses.writes), std::move(accesses.indexedSignals),
                    std::move(processResets), std::move(processClocks),
                    std::move(accesses.directTransfers),
                    std::move(accesses.shiftSynchronizers),
                    std::move(accesses.complexReads)});
            }
            process = processEnd > process ? processEnd - 1 : process;
        }
        result.push_back(std::move(unit));
        architecture = end;
    }
    return result;
}

} // namespace

namespace detail {
std::vector<UnitTimingInfo> computeTimingInfoUncached(const core::SourceFile& source) {
    if (source.language() == core::HdlLanguage::Verilog ||
        source.language() == core::HdlLanguage::SystemVerilog) return verilogTiming(source);
    if (source.language() == core::HdlLanguage::Vhdl) return vhdlTiming(source);
    return {};
}
} // namespace detail

std::vector<UnitTimingInfo> extractTimingInfo(const core::SourceFile& source) {
    return *extractTimingInfoView(source);
}

} // namespace fpga::parser
