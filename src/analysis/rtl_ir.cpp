#include "analysis/rtl_ir.h"

#include "analysis/standard_profiles.h"
#include "project/constraints.h"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <limits>
#include <queue>
#include <utility>

namespace fpga::analysis::ir {
namespace {

bool isVerilogKeyword(std::string_view word) noexcept {
    static const std::unordered_set<std::string_view> keywords{
        "always", "always_comb", "always_ff", "always_latch", "and", "assign",
        "automatic", "begin", "buf", "bufif0", "bufif1", "case", "casex", "casez",
        "const", "default", "defparam", "disable", "do", "edge", "else", "end",
        "endcase", "endfunction", "endgenerate", "endmodule", "endpackage",
        "endtask", "enum", "for", "force", "forever", "fork", "function",
        "generate", "genvar", "if", "iff", "initial", "inout", "input", "int",
        "integer", "join", "join_any", "join_none", "localparam", "logic",
        "longint", "macromodule", "module", "nand", "negedge", "nmos", "nor",
        "not", "notif0", "notif1", "or", "output", "package", "packed",
        "parameter", "pmos", "posedge", "pull0", "pull1", "real", "realtime",
        "reg", "release", "repeat", "return", "shortint", "signed", "static",
        "struct", "supply0", "supply1", "task", "time", "tri", "tri0", "tri1",
        "triand", "trior", "trireg", "typedef", "union", "unsigned", "uwire",
        "var", "void", "wait", "wand", "while", "wire", "wor", "xnor", "xor"
    };
    return keywords.contains(word);
}

bool isVhdlKeyword(std::string_view lowerWord) noexcept {
    static const std::unordered_set<std::string_view> keywords{
        "abs", "access", "after", "alias", "all", "and", "architecture", "array",
        "assert", "attribute", "begin", "block", "body", "buffer", "bus", "case",
        "component", "configuration", "constant", "disconnect", "downto", "else",
        "elsif", "end", "entity", "exit", "file", "for", "function", "generate",
        "generic", "group", "guarded", "if", "impure", "in", "inertial", "inout",
        "is", "label", "library", "linkage", "literal", "loop", "map", "mod",
        "nand", "new", "next", "nor", "not", "null", "of", "on", "open", "or",
        "others", "out", "package", "port", "postponed", "procedure", "process",
        "pure", "range", "record", "register", "reject", "rem", "report", "return",
        "rol", "ror", "select", "severity", "signal", "shared", "sla", "sll",
        "sra", "srl", "subtype", "then", "to", "transport", "type", "unaffected",
        "units", "until", "use", "variable", "wait", "when", "while", "with",
        "xnor", "xor", "rising_edge", "falling_edge", "std_logic",
        "std_logic_vector", "std_ulogic", "std_ulogic_vector", "unsigned",
        "signed", "integer", "natural", "positive", "boolean", "bit", "bit_vector",
        "true", "false", "event", "to_unsigned", "to_signed", "to_integer",
        "resize", "conv_integer", "conv_std_logic_vector"
    };
    return keywords.contains(lowerWord);
}

bool isClockBufferTarget(std::string_view target) noexcept {
    const auto low = asciiLower(target);
    return low == "bufg" || low == "bufgce" || low == "bufgmux" ||
           low == "bufgmux_ctrl" || low == "bufh" || low == "bufhce" ||
           low == "bufr" || low == "bufio" || low == "ibufg" ||
           low == "ibufgds" || low == "clkint" || low == "clkbuf" ||
           low == "global" || low == "altclkctrl" || low == "gbuf" ||
           low.starts_with("bufg_") || low.starts_with("clkint");
}

bool isClockGenTarget(std::string_view target) noexcept {
    const auto low = asciiLower(target);
    return low.find("pll") != std::string::npos ||
           low.find("mmcm") != std::string::npos ||
           low.find("dcm") != std::string::npos ||
           low.find("clkwiz") != std::string::npos ||
           low.find("clk_wiz") != std::string::npos ||
           low.find("clk_gen") != std::string::npos ||
           low.find("clkgen") != std::string::npos;
}

bool isClockModuleName(std::string_view name) noexcept {
    const auto low = asciiLower(name);
    return low.find("clk") != std::string::npos || low.find("clock") != std::string::npos ||
           low.find("pll") != std::string::npos || low.find("mmcm") != std::string::npos;
}

bool isResetModuleName(std::string_view name) noexcept {
    const auto low = asciiLower(name);
    return low.find("rst") != std::string::npos || low.find("reset") != std::string::npos;
}

bool isResetLikeName(std::string_view name) noexcept {
    const auto low = asciiLower(name);
    return low.starts_with("rst") || low.starts_with("reset") ||
           low.starts_with("arst") || low.starts_with("srst") ||
           low.ends_with("_rst") || low.ends_with("_rst_n") ||
           low.ends_with("_rstn") || low.ends_with("_reset");
}

std::optional<std::pair<std::int64_t, std::optional<std::size_t>>>
parseVerilogNumericLiteral(std::string_view text, bool* hasXZ = nullptr, bool* hasZ = nullptr) {
    if (text.empty()) return std::nullopt;
    std::string cleaned;
    cleaned.reserve(text.size());
    for (char c : text) {
        if (c != '_') cleaned.push_back(asciiLowerChar(c));
    }
    if (cleaned.empty()) return std::nullopt;

    const auto quote = cleaned.find('\'');
    if (quote == std::string::npos) {
        std::int64_t val = 0;
        const auto [ptr, ec] = std::from_chars(cleaned.data(), cleaned.data() + cleaned.size(), val, 10);
        if (ec != std::errc{} || ptr != cleaned.data() + cleaned.size()) return std::nullopt;
        return std::pair{val, std::optional<std::size_t>{}};
    }

    std::optional<std::size_t> width;
    if (quote > 0) {
        std::size_t w = 0;
        const auto [ptr, ec] = std::from_chars(cleaned.data(), cleaned.data() + quote, w, 10);
        if (ec != std::errc{} || ptr != cleaned.data() + quote || w == 0) return std::nullopt;
        width = w;
    }

    std::size_t pos = quote + 1;
    if (pos >= cleaned.size()) return std::nullopt;
    // SV unsized single-bit tick literal: '0, '1, 'x, 'z
    if (quote == 0 && cleaned.size() == 2 &&
        (cleaned[1] == '0' || cleaned[1] == '1' || cleaned[1] == 'x' || cleaned[1] == 'z')) {
        if (cleaned[1] == 'x' || cleaned[1] == 'z') {
            if (hasXZ) *hasXZ = true;
            if (cleaned[1] == 'z' && hasZ) *hasZ = true;
            return std::nullopt;
        }
        return std::pair{cleaned[1] == '1' ? std::int64_t{1} : std::int64_t{0}, width};
    }

    if (cleaned[pos] == 's') ++pos;
    if (pos >= cleaned.size()) return std::nullopt;
    int base = 10;
    if (cleaned[pos] == 'b') base = 2;
    else if (cleaned[pos] == 'o') base = 8;
    else if (cleaned[pos] == 'd') base = 10;
    else if (cleaned[pos] == 'h') base = 16;
    else return std::nullopt;
    ++pos;
    if (pos >= cleaned.size()) return std::nullopt;

    const std::string_view digits(cleaned.data() + pos, cleaned.size() - pos);
    for (char c : digits) {
        if (c == 'x' || c == 'z' || c == '?') {
            if (hasXZ) *hasXZ = true;
            if (c == 'z' && hasZ) *hasZ = true;
            return std::nullopt;
        }
    }
    unsigned long long uval = 0;
    const auto [ptr, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), uval, base);
    if (ec != std::errc{} || ptr != digits.data() + digits.size()) return std::nullopt;
    return std::pair{static_cast<std::int64_t>(uval), width};
}

std::optional<std::int64_t> parseVhdlNumericLiteral(std::string_view text) {
    if (text.empty()) return std::nullopt;
    std::string cleaned;
    cleaned.reserve(text.size());
    for (char c : text) {
        if (c != '_') cleaned.push_back(asciiLowerChar(c));
    }
    const auto hash1 = cleaned.find('#');
    if (hash1 != std::string::npos) {
        const auto hash2 = cleaned.find('#', hash1 + 1);
        if (hash2 == std::string::npos || hash2 <= hash1 + 1) return std::nullopt;
        int base = 10;
        const auto [p1, ec1] = std::from_chars(cleaned.data(), cleaned.data() + hash1, base, 10);
        if (ec1 != std::errc{} || p1 != cleaned.data() + hash1 || base < 2 || base > 16) return std::nullopt;
        unsigned long long uval = 0;
        const auto [p2, ec2] = std::from_chars(cleaned.data() + hash1 + 1, cleaned.data() + hash2, uval, base);
        if (ec2 != std::errc{} || p2 != cleaned.data() + hash2) return std::nullopt;
        return static_cast<std::int64_t>(uval);
    }
    std::int64_t val = 0;
    const auto [ptr, ec] = std::from_chars(cleaned.data(), cleaned.data() + cleaned.size(), val, 10);
    if (ec != std::errc{} || ptr != cleaned.data() + cleaned.size()) return std::nullopt;
    return val;
}

// Recursive-descent constant expression evaluator.
class ConstExprParser {
public:
    ConstExprParser(const std::vector<parser::HdlToken>& tokens,
                    std::size_t begin, std::size_t end,
                    const std::map<std::string, std::int64_t>& constants,
                    bool vhdl)
        : tokens_(tokens), pos_(begin), end_(end), constants_(constants), vhdl_(vhdl) {}

    std::optional<std::int64_t> parse() {
        auto val = parseTernary();
        if (!val || pos_ != end_) return std::nullopt;
        return val;
    }

private:
    const std::vector<parser::HdlToken>& tokens_;
    std::size_t pos_;
    std::size_t end_;
    const std::map<std::string, std::int64_t>& constants_;
    bool vhdl_;

    bool at(std::string_view s) const {
        return pos_ < end_ && (vhdl_ ? asciiEqualInsensitive(tokens_[pos_].text, s)
                                     : tokens_[pos_].text == s);
    }

    std::optional<std::int64_t> parseTernary() {
        auto cond = parseBitOr();
        if (!cond) return std::nullopt;
        if (!vhdl_ && at("?")) {
            ++pos_;
            auto tVal = parseTernary();
            if (!tVal || !at(":")) return std::nullopt;
            ++pos_;
            auto fVal = parseTernary();
            if (!fVal) return std::nullopt;
            return (*cond != 0) ? *tVal : *fVal;
        }
        return cond;
    }

    std::optional<std::int64_t> parseBitOr() {
        auto lhs = parseBitXor();
        while (lhs && (at("|") || (vhdl_ && at("or")))) {
            ++pos_;
            auto rhs = parseBitXor();
            if (!rhs) return std::nullopt;
            lhs = (*lhs) | (*rhs);
        }
        return lhs;
    }

    std::optional<std::int64_t> parseBitXor() {
        auto lhs = parseBitAnd();
        while (lhs && (at("^") || (vhdl_ && at("xor")))) {
            ++pos_;
            auto rhs = parseBitAnd();
            if (!rhs) return std::nullopt;
            lhs = (*lhs) ^ (*rhs);
        }
        return lhs;
    }

    std::optional<std::int64_t> parseBitAnd() {
        auto lhs = parseCompare();
        while (lhs && (at("&") || (vhdl_ && at("and")))) {
            ++pos_;
            auto rhs = parseCompare();
            if (!rhs) return std::nullopt;
            lhs = (*lhs) & (*rhs);
        }
        return lhs;
    }

    std::optional<std::int64_t> parseCompare() {
        auto lhs = parseShift();
        while (lhs && pos_ < end_) {
            const auto& op = tokens_[pos_].text;
            if (op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=" ||
                (vhdl_ && (op == "=" || op == "/="))) {
                ++pos_;
                auto rhs = parseShift();
                if (!rhs) return std::nullopt;
                if (op == "==" || op == "=") lhs = (*lhs == *rhs) ? 1 : 0;
                else if (op == "!=" || op == "/=") lhs = (*lhs != *rhs) ? 1 : 0;
                else if (op == "<") lhs = (*lhs < *rhs) ? 1 : 0;
                else if (op == "<=") lhs = (*lhs <= *rhs) ? 1 : 0;
                else if (op == ">") lhs = (*lhs > *rhs) ? 1 : 0;
                else if (op == ">=") lhs = (*lhs >= *rhs) ? 1 : 0;
            } else {
                break;
            }
        }
        return lhs;
    }

    std::optional<std::int64_t> parseShift() {
        auto lhs = parseAddSub();
        while (lhs && (at("<<") || at(">>") || at("<<<") || at(">>>"))) {
            const bool left = tokens_[pos_].text[0] == '<';
            ++pos_;
            auto rhs = parseAddSub();
            if (!rhs || *rhs < 0 || *rhs >= 63) return std::nullopt;
            lhs = left ? (*lhs << *rhs) : (*lhs >> *rhs);
        }
        return lhs;
    }

    std::optional<std::int64_t> parseAddSub() {
        auto lhs = parseMulDiv();
        while (lhs && (at("+") || at("-"))) {
            const bool add = tokens_[pos_].text == "+";
            ++pos_;
            auto rhs = parseMulDiv();
            if (!rhs) return std::nullopt;
            lhs = add ? (*lhs + *rhs) : (*lhs - *rhs);
        }
        return lhs;
    }

    std::optional<std::int64_t> parseMulDiv() {
        auto lhs = parsePower();
        while (lhs && (at("*") || at("/") || at("%") || (vhdl_ && (at("mod") || at("rem"))))) {
            const auto op = tokens_[pos_].text;
            ++pos_;
            auto rhs = parsePower();
            if (!rhs) return std::nullopt;
            if (op == "*") lhs = (*lhs) * (*rhs);
            else if (op == "/") {
                if (*rhs == 0) return std::nullopt;
                lhs = (*lhs) / (*rhs);
            } else {
                if (*rhs == 0) return std::nullopt;
                lhs = (*lhs) % (*rhs);
            }
        }
        return lhs;
    }

    std::optional<std::int64_t> parsePower() {
        auto base = parseUnary();
        if (!base) return std::nullopt;
        const bool isPowSingle = at("**");
        const bool isPowSplit = !isPowSingle && at("*") && pos_ + 1 < end_ && tokens_[pos_ + 1].text == "*";
        if (isPowSingle || isPowSplit) {
            pos_ += isPowSplit ? 2 : 1;
            auto exp = parsePower();
            if (!exp || *exp < 0 || *exp > 62) return std::nullopt;
            std::int64_t acc = 1;
            for (std::int64_t i = 0; i < *exp; ++i) {
                if (acc > (std::numeric_limits<std::int64_t>::max() / std::max<std::int64_t>(1, std::abs(*base))))
                    return std::nullopt;
                acc *= *base;
            }
            return acc;
        }
        return base;
    }

    std::optional<std::int64_t> parseUnary() {
        if (at("+")) { ++pos_; return parseUnary(); }
        if (at("-")) {
            ++pos_;
            auto v = parseUnary();
            return v ? std::optional<std::int64_t>{-*v} : std::nullopt;
        }
        if (at("~")) {
            ++pos_;
            auto v = parseUnary();
            return v ? std::optional<std::int64_t>{~(*v)} : std::nullopt;
        }
        if (at("!")) {
            ++pos_;
            auto v = parseUnary();
            return v ? std::optional<std::int64_t>{*v == 0 ? 1 : 0} : std::nullopt;
        }
        return parsePrimary();
    }

    std::optional<std::int64_t> parsePrimary() {
        if (pos_ >= end_) return std::nullopt;
        if (at("(")) {
            ++pos_;
            auto inner = parseTernary();
            if (!inner || !at(")")) return std::nullopt;
            ++pos_;
            return inner;
        }
        // SystemVerilog $clog2(expr)
        if (!vhdl_ && tokens_[pos_].text == "$clog2" && pos_ + 1 < end_ && tokens_[pos_ + 1].text == "(") {
            pos_ += 2;
            auto arg = parseTernary();
            if (!arg || !at(")") || *arg < 0) return std::nullopt;
            ++pos_;
            if (*arg <= 1) return std::int64_t{0};
            std::uint64_t u = static_cast<std::uint64_t>(*arg - 1);
            return static_cast<std::int64_t>(std::bit_width(u));
        }
        // Verilog sized/unsized literal possibly split across number + 'b... tokens?
        // In standardTokens / tokenize, literals are usually single Number tokens or Number + ' + base.
        if (tokens_[pos_].kind == parser::HdlTokenKind::Number) {
            const auto& txt = tokens_[pos_].text;
            ++pos_;
            if (vhdl_) return parseVhdlNumericLiteral(txt);
            auto parsed = parseVerilogNumericLiteral(txt);
            return parsed ? std::optional<std::int64_t>{parsed->first} : std::nullopt;
        }
        if (tokens_[pos_].kind == parser::HdlTokenKind::Identifier) {
            std::string key = vhdl_ ? asciiLower(tokens_[pos_].text) : tokens_[pos_].text;
            ++pos_;
            // Ignore VHDL type conversion wrapper like natural(x) / integer(x)
            if (vhdl_ && (key == "integer" || key == "natural" || key == "positive") && at("(")) {
                ++pos_;
                auto arg = parseTernary();
                if (!arg || !at(")")) return std::nullopt;
                ++pos_;
                return arg;
            }
            const auto found = constants_.find(key);
            if (found != constants_.end()) return found->second;
            return std::nullopt;
        }
        return std::nullopt;
    }
};

std::size_t skipBalanced(const std::vector<parser::HdlToken>& tokens, std::size_t open, std::size_t limit) {
    if (open >= limit) return limit;
    const auto& opener = tokens[open].text;
    std::string_view closer;
    if (opener == "(") closer = ")";
    else if (opener == "[") closer = "]";
    else if (opener == "{") closer = "}";
    else return open + 1;
    int depth = 1;
    std::size_t i = open + 1;
    while (i < limit && depth > 0) {
        if (tokens[i].text == opener) ++depth;
        else if (tokens[i].text == closer) --depth;
        ++i;
    }
    return i;
}

std::size_t findVerilogStatementEnd(const std::vector<parser::HdlToken>& tokens, std::size_t start, std::size_t limit) {
    if (start >= limit) return limit;
    if (tokens[start].text == "begin") {
        int depth = 1;
        std::size_t i = start + 1;
        while (i < limit && depth > 0) {
            if (tokens[i].text == "begin") ++depth;
            else if (tokens[i].text == "end") --depth;
            ++i;
        }
        return i;
    }
    if (tokens[start].text == "case" || tokens[start].text == "casex" || tokens[start].text == "casez") {
        int depth = 1;
        std::size_t i = start + 1;
        while (i < limit && depth > 0) {
            if (tokens[i].text == "case" || tokens[i].text == "casex" || tokens[i].text == "casez") ++depth;
            else if (tokens[i].text == "endcase") --depth;
            ++i;
        }
        return i;
    }
    if (tokens[start].text == "if") {
        std::size_t i = start + 1;
        if (i < limit && tokens[i].text == "(") i = skipBalanced(tokens, i, limit);
        i = findVerilogStatementEnd(tokens, i, limit);
        if (i < limit && tokens[i].text == "else") {
            i = findVerilogStatementEnd(tokens, i + 1, limit);
        }
        return i;
    }
    if (tokens[start].text == "for" || tokens[start].text == "while" || tokens[start].text == "repeat") {
        std::size_t i = start + 1;
        if (i < limit && tokens[i].text == "(") i = skipBalanced(tokens, i, limit);
        return findVerilogStatementEnd(tokens, i, limit);
    }
    int parens = 0, brackets = 0, braces = 0;
    for (std::size_t i = start; i < limit; ++i) {
        const auto& t = tokens[i].text;
        if (t == "(") ++parens;
        else if (t == ")" && parens > 0) --parens;
        else if (t == "[") ++brackets;
        else if (t == "]" && brackets > 0) --brackets;
        else if (t == "{") ++braces;
        else if (t == "}" && braces > 0) --braces;
        else if (t == ";" && parens == 0 && brackets == 0 && braces == 0) return i + 1;
    }
    return limit;
}

void emitIrViolation(AnalysisResult& result, std::string_view clauseId,
                     const core::SourceLocation& loc, std::string message,
                     std::optional<std::string> module = std::nullopt,
                     std::optional<std::string> signal = std::nullopt) {
    const auto detail = findStandardRuleDetail(clauseId);
    const auto inventory = standardRuleInventory();
    Severity sev = Severity::Warning;
    for (const auto& entry : inventory) {
        if (entry.clauseId == clauseId) {
            sev = entry.severity;
            break;
        }
    }
    Violation v;
    v.ruleId = std::string(clauseId);
    v.severity = sev;
    v.message = std::move(message);
    v.description = detail ? std::string(detail->summary) : std::string{};
    v.recommendation = "按照该 GJB 条款及标准中的遵循示例修改代码。";
    v.file = loc.file;
    v.line = loc.line == 0 ? 1 : loc.line;
    v.column = loc.column == 0 ? 1 : loc.column;
    v.module = std::move(module);
    v.signal = std::move(signal);
    result.violations.push_back(std::move(v));
}

bool exprTokenHasZ(const parser::HdlToken& tok, bool vhdl) {
    if (vhdl) {
        if (tok.kind == parser::HdlTokenKind::String) {
            return tok.text.find('Z') != std::string::npos ||
                   tok.text.find('z') != std::string::npos;
        }
        return false;
    }
    if (tok.kind == parser::HdlTokenKind::Number) {
        bool hasXZ = false, hasZ = false;
        static_cast<void>(parseVerilogNumericLiteral(tok.text, &hasXZ, &hasZ));
        return hasZ;
    }
    return false;
}

bool isCombOperator(std::string_view text, bool vhdl) noexcept {
    if (!vhdl) {
        return text == "&" || text == "|" || text == "^" || text == "~" || text == "!" ||
               text == "&&" || text == "||" || text == "~&" || text == "~|" || text == "~^" ||
               text == "^~" || text == "+" || text == "-" || text == "*" || text == "/" ||
               text == "%" || text == "<<" || text == ">>" || text == "<<<" || text == ">>>" ||
               text == "?" || text == "==" || text == "!=" || text == "<" || text == "<=" ||
               text == ">" || text == ">=";
    }
    const auto low = asciiLower(text);
    return low == "and" || low == "or" || low == "xor" || low == "nand" || low == "nor" ||
           low == "xnor" || low == "not" || low == "+" || low == "-" || low == "*" ||
           low == "/" || low == "mod" || low == "rem" || low == "=" || low == "/=" ||
           low == "<" || low == "<=" || low == ">" || low == ">=" || low == "when";
}

// Compute transitive combinational reachability per unit using topological / fixed-point propagation.
void computeCombinationalReachability(UnitIr& unit) {
    // Direct combinational dependencies: netKey -> (set of source keys, hasCombOp)
    struct DirectComb {
        std::set<std::string> deps;
        bool hasOp{false};
    };
    std::unordered_map<std::string, DirectComb> direct;

    auto recordComb = [&](const AssignmentIr& asg) {
        if (asg.targetKey.empty()) return;
        // Skip sequential registers from being treated as pure combinational pass-throughs
        if (unit.registerClockDomain.contains(asg.targetKey)) return;
        auto& entry = direct[asg.targetKey];
        if (asg.rhsIsCombExpr || asg.isConditional) entry.hasOp = true;
        for (const auto& k : asg.rhsKeys) {
            if (k != asg.targetKey) entry.deps.insert(k);
        }
        for (const auto& k : asg.tristateEnableKeys) {
            if (k != asg.targetKey) entry.deps.insert(k);
        }
    };

    for (const auto& asg : unit.continuousAssignments) recordComb(asg);
    for (const auto& asg : unit.proceduralAssignments) {
        if (!asg.isNonBlocking && !unit.registerClockDomain.contains(asg.targetKey)) {
            recordComb(asg);
        }
    }

    // Also include non-clock-buffer pass-throughs? Stop at clock buffers (BUFG breaks comb/ripple).
    // Fixed-point BFS per combinational net (bounded depth to stay O(V+E)).
    for (const auto& [netKey, info] : direct) {
        UnitIr::CombReach reach;
        reach.hasCombinationalOp = info.hasOp;
        std::unordered_set<std::string> visited{netKey};
        std::queue<std::string> q;
        for (const auto& d : info.deps) {
            if (visited.insert(d).second) q.push(d);
        }
        while (!q.empty()) {
            const auto cur = std::move(q.front());
            q.pop();
            if (unit.bufferedClockNets.contains(cur)) {
                reach.sourceKeys.insert(cur);
                continue;
            }
            const auto it = direct.find(cur);
            if (it != direct.end() && !unit.registerClockDomain.contains(cur)) {
                if (it->second.hasOp) reach.hasCombinationalOp = true;
                for (const auto& nxt : it->second.deps) {
                    if (visited.insert(nxt).second) q.push(nxt);
                }
            } else {
                reach.sourceKeys.insert(cur);
            }
        }
        unit.combReachability.emplace(netKey, std::move(reach));
    }
}

std::string formatFsmConditionExpr(const std::vector<parser::HdlToken>& tokens,
                                   std::size_t begin, std::size_t end) {
    // Strip redundant outer parentheses `((a == 1))` -> `a == 1`
    while (begin + 1 < end && tokens[begin].text == "(" && tokens[end - 1].text == ")") {
        int depth = 0;
        bool wrapsAll = true;
        for (std::size_t i = begin; i < end; ++i) {
            if (tokens[i].text == "(") ++depth;
            else if (tokens[i].text == ")") {
                --depth;
                if (depth == 0 && i + 1 < end) { wrapsAll = false; break; }
            }
        }
        if (wrapsAll) { ++begin; --end; } else break;
    }
    std::string out;
    auto isNoSpaceBefore = [](std::string_view t) {
        return t == ")" || t == "]" || t == "," || t == ";" || t == "[" || t == "." || t == "'";
    };
    auto isNoSpaceAfter = [](std::string_view t) {
        return t == "(" || t == "[" || t == "!" || t == "~" || t == "." || t == "'";
    };
    for (std::size_t i = begin; i < end && i < tokens.size(); ++i) {
        const std::string_view tok = tokens[i].text;
        if (!out.empty()) {
            const std::string_view prev = tokens[i - 1].text;
            if (!isNoSpaceBefore(tok) && !isNoSpaceAfter(prev)) {
                out.push_back(' ');
            }
        }
        out.append(tok);
    }
    return out;
}

std::string negateFsmCondition(const std::string& cond, bool vhdl) {
    if (cond.empty()) return {};
    if (!vhdl) {
        if (cond.size() > 1 && cond[0] == '!' && cond[1] != '(' &&
            cond.find(' ') == std::string::npos) {
            return cond.substr(1);
        }
        const bool simple = cond.find(' ') == std::string::npos;
        return simple ? ("!" + cond) : ("!(" + cond + ")");
    }
    return "not (" + cond + ")";
}

std::string joinFsmConditions(const std::vector<std::string>& conds, bool vhdl) {
    std::string out;
    const std::string sep = vhdl ? " and " : " && ";
    for (const auto& c : conds) {
        if (c.empty()) continue;
        if (!out.empty()) out += sep;
        out += c;
    }
    return out;
}

void detectVerifiedResetBridges(UnitIr& unit) {
    std::unordered_map<std::string, const SequentialRegisterIr*> regByKey;
    for (const auto& reg : unit.registers) regByKey[reg.regKey] = &reg;
    // Stage 1: async reset, clocked branch assigns constant (no non-self data sources & no comb ops).
    std::unordered_set<std::string> stage1Keys;
    for (const auto& reg : unit.registers) {
        if (!reg.asyncReset || !reg.resetKey || reg.rhsHasCombLogic) continue;
        if (reg.dataSourceKeys.empty()) {
            stage1Keys.insert(reg.regKey);
        }
    }
    // Stage 2: direct single-signal capture from Stage 1 in same clock domain with same async reset.
    for (const auto& reg : unit.registers) {
        if (!reg.asyncReset || !reg.resetKey || reg.rhsHasCombLogic || !reg.directFromSingleSignal) continue;
        if (!stage1Keys.contains(reg.directSourceKey)) continue;
        const auto s1It = regByKey.find(reg.directSourceKey);
        if (s1It != regByKey.end() && s1It->second->clockKey == reg.clockKey &&
            s1It->second->resetKey == reg.resetKey) {
            unit.verifiedResetBridges.insert(reg.regKey);
        }
    }
}

void parseVerilogUnit(UnitIr& unit, const TokenIndex& idx,
                      const std::map<std::string, std::int64_t>* initialParamOverrides = nullptr) {
    const auto& tokens = *unit.tokens;
    const std::size_t begin = unit.beginToken;
    const std::size_t end = unit.endToken;
    if (initialParamOverrides) {
        for (const auto& [k, v] : *initialParamOverrides) unit.constants[k] = v;
    }

    // 1. Collect parameter / localparam / enum constants (iterative for dependent params like W2 = W1 - 1).
    struct RawParam {
        std::string name;
        std::size_t exprBegin{0};
        std::size_t exprEnd{0};
    };
    std::vector<RawParam> rawParams;
    for (std::size_t i = begin; i + 2 < end; ++i) {
        const auto& t = tokens[i].text;
        if (t == "parameter" || t == "localparam") {
            std::size_t j = i + 1;
            // Skip optional type/signed/range before name
            while (j < end && tokens[j].text != ";" && tokens[j].text != ")") {
                if (tokens[j].text == "[") {
                    j = (idx.closeDelim[j] < end) ? idx.closeDelim[j] + 1 : skipBalanced(tokens, j, end);
                    continue;
                }
                if (tokens[j].kind == parser::HdlTokenKind::Identifier &&
                    !isVerilogKeyword(tokens[j].text) &&
                    j + 1 < end && tokens[j + 1].text == "=") {
                    const std::string pname = tokens[j].text;
                    const std::size_t eBegin = j + 2;
                    std::size_t eEnd = eBegin;
                    int p = 0, b = 0, br = 0;
                    while (eEnd < end) {
                        const auto& s = tokens[eEnd].text;
                        if (s == "(") ++p;
                        else if (s == ")") { if (p == 0) break; --p; }
                        else if (s == "[") ++b;
                        else if (s == "]" && b > 0) --b;
                        else if (s == "{") ++br;
                        else if (s == "}" && br > 0) --br;
                        else if ((s == "," || s == ";") && p == 0 && b == 0 && br == 0) break;
                        ++eEnd;
                    }
                    rawParams.push_back({pname, eBegin, eEnd});
                    j = eEnd;
                    if (j < end && tokens[j].text == ",") { ++j; continue; }
                    break;
                }
                ++j;
            }
            i = j;
        }
    }
    // Resolve constants in up to 4 passes for chained parameters.
    for (int pass = 0; pass < 4; ++pass) {
        bool progressed = false;
        for (const auto& rp : rawParams) {
            if (unit.constants.contains(rp.name)) continue;
            if (auto val = evaluateConstExpr(tokens, rp.exprBegin, rp.exprEnd, unit.constants, false)) {
                unit.constants[rp.name] = *val;
                progressed = true;
            }
        }
        if (!progressed) break;
    }

    // Parse packed range `[msb:lsb]` starting at `openBracket`.
    auto parsePackedRange = [&](std::size_t openBracket, std::size_t limit)
        -> std::optional<std::pair<std::int64_t, std::int64_t>> {
        if (openBracket >= limit || tokens[openBracket].text != "[") return std::nullopt;
        const std::size_t closeBracket = (idx.closeDelim[openBracket] < limit)
            ? idx.closeDelim[openBracket] : skipBalanced(tokens, openBracket, limit) - 1;
        if (closeBracket >= limit || tokens[closeBracket].text != "]") return std::nullopt;
        std::size_t colon = closeBracket;
        int p = 0;
        for (std::size_t k = openBracket + 1; k < closeBracket; ++k) {
            if (tokens[k].text == "(") ++p;
            else if (tokens[k].text == ")" && p > 0) --p;
            else if (tokens[k].text == ":" && p == 0) { colon = k; break; }
        }
        if (colon == closeBracket) return std::nullopt;
        auto msb = evaluateConstExpr(tokens, openBracket + 1, colon, unit.constants, false);
        auto lsb = evaluateConstExpr(tokens, colon + 1, closeBracket, unit.constants, false);
        if (!msb || !lsb) return std::nullopt;
        return std::pair{*msb, *lsb};
    };

    // 1b. Collect SystemVerilog `typedef enum [logic [msb:lsb]] { A [= val], B, ... } type_t;`
    struct SvEnumDef {
        std::size_t width{1};
        std::map<std::string, std::int64_t> literals;
    };
    std::map<std::string, SvEnumDef> svEnumTypes;
    for (std::size_t i = begin; i + 4 < end; ++i) {
        if (tokens[i].text != "typedef" || tokens[i + 1].text != "enum") continue;
        std::size_t k = i + 2;
        std::optional<std::size_t> explicitWidth;
        while (k < end && tokens[k].text != "{" && tokens[k].text != ";") {
            if (tokens[k].text == "[") {
                if (auto r = parsePackedRange(k, end)) {
                    explicitWidth = static_cast<std::size_t>(std::abs(r->first - r->second) + 1);
                }
                k = (idx.closeDelim[k] < end) ? idx.closeDelim[k] + 1 : skipBalanced(tokens, k, end);
                continue;
            }
            ++k;
        }
        if (k >= end || tokens[k].text != "{") continue;
        const std::size_t closeBrace = (idx.closeDelim[k] < end)
            ? idx.closeDelim[k] : skipBalanced(tokens, k, end) - 1;
        if (closeBrace + 1 >= end) continue;
        SvEnumDef def;
        std::int64_t nextVal = 0;
        for (std::size_t m = k + 1; m < closeBrace; ) {
            if (tokens[m].kind == parser::HdlTokenKind::Identifier && !isVerilogKeyword(tokens[m].text)) {
                const std::string lit = tokens[m].text;
                std::size_t itemEnd = m + 1;
                while (itemEnd < closeBrace && tokens[itemEnd].text != ",") ++itemEnd;
                if (m + 2 < itemEnd && tokens[m + 1].text == "=") {
                    if (auto val = evaluateConstExpr(tokens, m + 2, itemEnd, unit.constants, false)) {
                        nextVal = *val;
                    }
                }
                def.literals[lit] = nextVal;
                unit.constants[lit] = nextVal;
                ++nextVal;
                m = itemEnd + 1;
            } else {
                ++m;
            }
        }
        if (!def.literals.empty() && tokens[closeBrace + 1].kind == parser::HdlTokenKind::Identifier) {
            def.width = explicitWidth.value_or(
                std::max<std::size_t>(2, std::bit_width(def.literals.size())));
            svEnumTypes[tokens[closeBrace + 1].text] = std::move(def);
        }
        i = closeBrace + 1;
    }

    // 2. Collect ports & signal declarations (ANSI header + module body).
    auto registerDecl = [&](const std::string& name, bool isPort, parser::PortDirection dir,
                            bool isReg, bool isWire, bool isSigned,
                            std::optional<std::pair<std::int64_t, std::int64_t>> range,
                            std::optional<std::pair<std::int64_t, std::int64_t>> arrRange,
                            const parser::HdlToken& nameTok,
                            bool hasUnpackedArrayDim = false) {
        auto& sig = unit.signals[name];
        if (sig.name.empty()) {
            sig.name = name;
            sig.key = name;
            sig.location = {unit.source->path(), nameTok.line, nameTok.column, nameTok.offset};
        }
        if (isPort) {
            sig.isPort = true;
            if (dir != parser::PortDirection::Unknown) sig.portDirection = dir;
        }
        if (isReg) sig.isReg = true;
        if (isWire) sig.isWire = true;
        if (isSigned) sig.isSigned = true;
        if (range) {
            sig.msb = range->first;
            sig.lsb = range->second;
            sig.width = static_cast<std::size_t>(std::abs(range->first - range->second) + 1);
        } else if (!sig.width) {
            sig.width = 1;
        }
        if (arrRange || hasUnpackedArrayDim) {
            sig.isArray = true;
            if (arrRange) {
                sig.arrayLow = std::min(arrRange->first, arrRange->second);
                sig.arrayHigh = std::max(arrRange->first, arrRange->second);
            }
        }
    };

    // Scan ANSI port header if present: module name [import pkg::*;]* #(...) ( ... );
    std::size_t cursor = begin + 2;
    if (cursor < end && (tokens[cursor].text == "automatic" || tokens[cursor].text == "static")) {
        ++cursor;
    }
    while (cursor < end && tokens[cursor].text == "import") {
        while (cursor < end && tokens[cursor].text != ";") ++cursor;
        if (cursor < end && tokens[cursor].text == ";") ++cursor;
    }
    if (cursor < end && tokens[cursor].text == "#") {
        ++cursor;
        if (cursor < end && tokens[cursor].text == "(") {
            cursor = (idx.closeDelim[cursor] < end) ? idx.closeDelim[cursor] + 1 : skipBalanced(tokens, cursor, end);
        }
    }
    if (cursor < end && tokens[cursor].text == "(") {
        const std::size_t portClose = (idx.closeDelim[cursor] < end)
            ? idx.closeDelim[cursor] : skipBalanced(tokens, cursor, end) - 1;
        parser::PortDirection curDir = parser::PortDirection::Unknown;
        bool curReg = false, curWire = false, curSigned = false, curCustomType = false;
        std::optional<std::pair<std::int64_t, std::int64_t>> curRange;
        bool seenDirInHeader = false;
        for (std::size_t k = cursor + 1; k < portClose; ++k) {
            const auto& w = tokens[k].text;
            if (w == "input" || w == "output" || w == "inout") {
                seenDirInHeader = true;
                curDir = (w == "input") ? parser::PortDirection::Input
                       : (w == "output") ? parser::PortDirection::Output
                       : parser::PortDirection::Inout;
                curReg = false; curWire = false; curSigned = false; curCustomType = false;
                curRange.reset();
            } else if (w == "reg" || w == "logic" || w == "bit") {
                curReg = true;
            } else if (w == "wire" || w == "tri") {
                curWire = true;
            } else if (w == "signed") {
                curSigned = true;
            } else if (w == "unsigned") {
                curSigned = false;
            } else if (w == "int" || w == "integer") {
                curReg = true; curSigned = true; curRange = std::pair<std::int64_t, std::int64_t>{31, 0};
            } else if (w == "var" || w == "const" || w == "ref") {
                continue;
            } else if (w == "[") {
                curRange = parsePackedRange(k, portClose);
                k = (idx.closeDelim[k] < portClose) ? idx.closeDelim[k] : skipBalanced(tokens, k, portClose) - 1;
            } else if (w == "=") {
                int p = 0, b = 0, br = 0;
                ++k;
                while (k < portClose) {
                    const auto& s = tokens[k].text;
                    if (s == "(") ++p;
                    else if (s == ")" && p > 0) --p;
                    else if (s == "[") ++b;
                    else if (s == "]" && b > 0) --b;
                    else if (s == "{") ++br;
                    else if (s == "}" && br > 0) --br;
                    else if (s == "," && p == 0 && b == 0 && br == 0) break;
                    ++k;
                }
            } else if (tokens[k].kind == parser::HdlTokenKind::Identifier && !isVerilogKeyword(w)) {
                // Skip package-qualified type prefix `pkg::type_t`
                if (k + 2 < portClose && tokens[k + 1].text == "::") {
                    curCustomType = true;
                    curRange.reset();
                    k += 2;
                    while (k + 2 < portClose && tokens[k + 1].text == "::") k += 2;
                    continue;
                }
                // Skip unqualified custom typedef name when followed directly by port name or `[`
                if (seenDirInHeader && !curReg && !curWire && k + 1 < portClose &&
                    (tokens[k + 1].kind == parser::HdlTokenKind::Identifier && !isVerilogKeyword(tokens[k + 1].text))) {
                    curCustomType = true;
                    if (const auto eIt = svEnumTypes.find(w); eIt != svEnumTypes.end()) {
                        curRange = std::pair<std::int64_t, std::int64_t>{
                            static_cast<std::int64_t>(eIt->second.width) - 1, 0};
                    } else {
                        curRange.reset();
                    }
                    continue;
                }
                if (seenDirInHeader) {
                    std::optional<std::pair<std::int64_t, std::int64_t>> arrRange;
                    bool hasUnpacked = false;
                    std::size_t afterName = k + 1;
                    if (afterName < portClose && tokens[afterName].text == "[") {
                        hasUnpacked = true;
                        arrRange = parsePackedRange(afterName, portClose);
                        afterName = (idx.closeDelim[afterName] < portClose)
                            ? idx.closeDelim[afterName] + 1
                            : skipBalanced(tokens, afterName, portClose);
                        while (afterName < portClose && tokens[afterName].text == "[") {
                            afterName = (idx.closeDelim[afterName] < portClose)
                                ? idx.closeDelim[afterName] + 1
                                : skipBalanced(tokens, afterName, portClose);
                        }
                    }
                    if (!curCustomType || curRange.has_value()) {
                        registerDecl(w, true, curDir, curReg, curWire, curSigned, curRange, arrRange,
                                     tokens[k], hasUnpacked);
                    } else {
                        // Unknown width typedef/struct port: mark as port without fabricating 1-bit width
                        auto& sig = unit.signals[w];
                        if (sig.name.empty()) {
                            sig.name = w;
                            sig.key = w;
                            sig.location = {unit.source->path(), tokens[k].line, tokens[k].column, tokens[k].offset};
                        }
                        sig.isPort = true;
                        sig.portDirection = curDir;
                        sig.width = 0;
                    }
                    k = afterName - 1;
                }
            }
        }
        cursor = portClose + 1;
    }

    // Scan module body declarations, continuous assigns, instances, and always blocks (including inside generate!).
    bool inSubprogram = false;
    for (std::size_t i = cursor; i < end; ++i) {
        const auto& w = tokens[i].text;
        if (w == "function" || w == "task") { inSubprogram = true; continue; }
        if (w == "endfunction" || w == "endtask") { inSubprogram = false; continue; }
        if (inSubprogram) continue;

        // SystemVerilog enum variable declarations: `state_t cur_state, next_state;`
        if (const auto eIt = svEnumTypes.find(w); eIt != svEnumTypes.end()) {
            const std::size_t wBits = eIt->second.width;
            const std::pair<std::int64_t, std::int64_t> eRange{static_cast<std::int64_t>(wBits) - 1, 0};
            std::size_t j = i + 1;
            while (j < end && tokens[j].text != ";") {
                if (tokens[j].kind == parser::HdlTokenKind::Identifier && !isVerilogKeyword(tokens[j].text)) {
                    registerDecl(tokens[j].text, false, parser::PortDirection::Unknown,
                                 true, false, false, eRange, std::nullopt, tokens[j]);
                    unit.signals[tokens[j].text].isEnum = true;
                    unit.signals[tokens[j].text].typeName = w;
                }
                ++j;
            }
            i = j;
            continue;
        }

        // Declarations: input / output / inout / wire / reg / logic / tri / integer
        if (w == "input" || w == "output" || w == "inout" ||
            w == "wire" || w == "reg" || w == "logic" || w == "tri" || w == "integer") {
            const bool isPort = (w == "input" || w == "output" || w == "inout");
            parser::PortDirection dir = (w == "input") ? parser::PortDirection::Input
                                      : (w == "output") ? parser::PortDirection::Output
                                      : (w == "inout") ? parser::PortDirection::Inout
                                      : parser::PortDirection::Unknown;
            bool isReg = (w == "reg" || w == "logic" || w == "integer");
            bool isWire = (w == "wire" || w == "tri");
            bool isSigned = (w == "integer");
            std::optional<std::pair<std::int64_t, std::int64_t>> range;
            if (w == "integer") range = std::pair<std::int64_t, std::int64_t>{31, 0};

            std::size_t j = i + 1;
            while (j < end && tokens[j].text != ";") {
                const auto& tw = tokens[j].text;
                if (tw == "input" || tw == "output" || tw == "inout") {
                    --j;
                    break;
                }
                if (tw == "reg" || tw == "logic") { isReg = true; ++j; continue; }
                if (tw == "wire" || tw == "tri") { isWire = true; ++j; continue; }
                if (tw == "signed") { isSigned = true; ++j; continue; }
                if (tw == "unsigned") { isSigned = false; ++j; continue; }
                if (tw == "[") {
                    range = parsePackedRange(j, end);
                    j = (idx.closeDelim[j] < end) ? idx.closeDelim[j] + 1 : skipBalanced(tokens, j, end);
                    continue;
                }
                if (tokens[j].kind == parser::HdlTokenKind::Identifier && !isVerilogKeyword(tw)) {
                    const auto nameIdx = j;
                    std::optional<std::pair<std::int64_t, std::int64_t>> arrRange;
                    bool hasUnpackedArrayDim = false;
                    ++j;
                    if (j < end && tokens[j].text == "[") {
                        hasUnpackedArrayDim = true;
                        arrRange = parsePackedRange(j, end);
                        j = (idx.closeDelim[j] < end) ? idx.closeDelim[j] + 1 : skipBalanced(tokens, j, end);
                        while (j < end && tokens[j].text == "[") {
                            j = (idx.closeDelim[j] < end) ? idx.closeDelim[j] + 1 : skipBalanced(tokens, j, end);
                        }
                    }
                    registerDecl(tw, isPort, dir, isReg, isWire, isSigned, range, arrRange, tokens[nameIdx], hasUnpackedArrayDim);
                    // Skip inline initializer `= expr`
                    if (j < end && tokens[j].text == "=") {
                        ++j;
                        int p = 0, b = 0, br = 0;
                        while (j < end) {
                            const auto& s = tokens[j].text;
                            if (s == "(") ++p;
                            else if (s == ")" && p > 0) --p;
                            else if (s == "[") ++b;
                            else if (s == "]" && b > 0) --b;
                            else if (s == "{") ++br;
                            else if (s == "}" && br > 0) --br;
                            else if ((s == "," || s == ";") && p == 0 && b == 0 && br == 0) break;
                            ++j;
                        }
                    }
                    if (j < end && tokens[j].text == ",") { ++j; continue; }
                    continue;
                }
                ++j;
            }
            i = j;
            continue;
        }

        // Continuous assignment: assign lhs = rhs;
        if (w == "assign") {
            std::size_t stmtEnd = findVerilogStatementEnd(tokens, i + 1, end);
            // Skip optional drive strength / delay
            std::size_t lhsStart = i + 1;
            if (lhsStart < stmtEnd && tokens[lhsStart].text == "#") {
                ++lhsStart;
                if (lhsStart < stmtEnd && tokens[lhsStart].text == "(")
                    lhsStart = skipBalanced(tokens, lhsStart, stmtEnd);
                else if (lhsStart < stmtEnd) ++lhsStart;
            }
            std::size_t eq = lhsStart;
            int p = 0, b = 0, br = 0;
            while (eq < stmtEnd) {
                const auto& s = tokens[eq].text;
                if (s == "(") ++p;
                else if (s == ")" && p > 0) --p;
                else if (s == "[") ++b;
                else if (s == "]" && b > 0) --b;
                else if (s == "{") ++br;
                else if (s == "}" && br > 0) --br;
                else if (s == "=" && p == 0 && b == 0 && br == 0) break;
                ++eq;
            }
            if (eq < stmtEnd && eq + 1 < stmtEnd) {
                const std::size_t rhsEnd = (stmtEnd > 0 && tokens[stmtEnd - 1].text == ";") ? stmtEnd - 1 : stmtEnd;
                AssignmentIr asg;
                asg.lhsBegin = lhsStart;
                asg.lhsEnd = eq;
                asg.rhsBegin = eq + 1;
                asg.rhsEnd = rhsEnd;
                asg.isContinuous = true;
                asg.location = {unit.source->path(), tokens[lhsStart].line, tokens[lhsStart].column, tokens[lhsStart].offset};
                if (tokens[lhsStart].kind == parser::HdlTokenKind::Identifier && !isVerilogKeyword(tokens[lhsStart].text)) {
                    asg.targetName = tokens[lhsStart].text;
                    asg.targetKey = tokens[lhsStart].text;
                }
                for (std::size_t k = asg.rhsBegin; k < asg.rhsEnd; ++k) {
                    if (exprTokenHasZ(tokens[k], false)) asg.drivesZ = true;
                    if (isCombOperator(tokens[k].text, false)) asg.rhsIsCombExpr = true;
                    if (tokens[k].text == "?") asg.isConditional = true;
                    if (tokens[k].kind == parser::HdlTokenKind::Identifier &&
                        !isVerilogKeyword(tokens[k].text) && !unit.constants.contains(tokens[k].text)) {
                        asg.rhsKeys.push_back(tokens[k].text);
                    }
                }
                unit.continuousAssignments.push_back(std::move(asg));
            }
            i = (stmtEnd > i) ? stmtEnd - 1 : i;
            continue;
        }

        // Always blocks (sequential or combinational, including inside generate blocks!)
        if (w == "always" || w == "always_ff" || w == "always_comb" || w == "always_latch") {
            bool isSequential = (w == "always_ff");
            std::string clockKey;
            bool risingEdge = true;
            std::optional<std::string> asyncResetKey;
            bool asyncResetHigh = true;

            std::size_t bodyStart = i + 1;
            if (bodyStart < end && tokens[bodyStart].text == "@") {
                ++bodyStart;
                if (bodyStart < end && tokens[bodyStart].text == "(") {
                    const std::size_t sensClose = (idx.closeDelim[bodyStart] < end)
                        ? idx.closeDelim[bodyStart] : skipBalanced(tokens, bodyStart, end) - 1;
                    std::vector<std::pair<std::string, bool>> edges;
                    for (std::size_t k = bodyStart + 1; k + 1 < sensClose; ++k) {
                        if (tokens[k].text == "posedge" || tokens[k].text == "negedge") {
                            const bool pos = (tokens[k].text == "posedge");
                            if (tokens[k + 1].kind == parser::HdlTokenKind::Identifier) {
                                edges.emplace_back(tokens[k + 1].text, pos);
                            }
                        }
                    }
                    if (!edges.empty()) {
                        isSequential = true;
                        clockKey = edges[0].first;
                        risingEdge = edges[0].second;
                        unit.clockKeys.insert(clockKey);
                        if (edges.size() >= 2) {
                            // Determine which edge is clock vs reset if first looks like reset
                            if (isResetLikeName(edges[0].first) && !isResetLikeName(edges[1].first)) {
                                asyncResetKey = edges[0].first;
                                asyncResetHigh = edges[0].second;
                                clockKey = edges[1].first;
                                risingEdge = edges[1].second;
                            } else {
                                asyncResetKey = edges[1].first;
                                asyncResetHigh = edges[1].second;
                            }
                            unit.clockKeys.insert(clockKey);
                            unit.resetKeys.insert(*asyncResetKey);
                            unit.asyncResetKeys.insert(*asyncResetKey);
                        }
                    }
                    bodyStart = sensClose + 1;
                } else if (bodyStart < end) {
                    ++bodyStart; // always @*
                }
            }
            const std::size_t bodyEnd = findVerilogStatementEnd(tokens, bodyStart, end);

            // Walk statements inside always block recursively to track conditions & assignments.
            struct CondFrame {
                std::vector<std::string> condKeys;
                bool condIsCombExpr{false};
                bool isResetCond{false};
                bool isElseBranch{false};
            };
            std::vector<CondFrame> condStack;

            // Collect per-register summary inside this sequential always block.
            std::unordered_map<std::string, SequentialRegisterIr> blockRegs;
            std::unordered_set<std::string> assignedInReset;
            std::unordered_set<std::string> assignedInNonReset;

            std::function<void(std::size_t, std::size_t)> walkStmt = [&](std::size_t sBegin, std::size_t sEnd) {
                std::size_t p = sBegin;
                while (p < sEnd) {
                    const auto& tw = tokens[p].text;
                    if (tw == "begin") {
                        // Skip optional `: block_label`
                        std::size_t inner = p + 1;
                        if (inner + 1 < sEnd && tokens[inner].text == ":") inner += 2;
                        const std::size_t blockEnd = findVerilogStatementEnd(tokens, p, sEnd);
                        const std::size_t innerEnd = (blockEnd > 0 && tokens[blockEnd - 1].text == "end")
                            ? blockEnd - 1 : blockEnd;
                        walkStmt(inner, innerEnd);
                        p = blockEnd;
                        continue;
                    }
                    if (tw == "if") {
                        std::size_t cStart = p + 1;
                        std::size_t cEnd = cStart;
                        if (cStart < sEnd && tokens[cStart].text == "(") {
                            cEnd = (idx.closeDelim[cStart] < sEnd)
                                ? idx.closeDelim[cStart] : skipBalanced(tokens, cStart, sEnd) - 1;
                        }
                        CondFrame frame;
                        for (std::size_t k = cStart + 1; k < cEnd; ++k) {
                            if (isCombOperator(tokens[k].text, false)) frame.condIsCombExpr = true;
                            if (tokens[k].kind == parser::HdlTokenKind::Identifier &&
                                !isVerilogKeyword(tokens[k].text) && !unit.constants.contains(tokens[k].text)) {
                                frame.condKeys.push_back(tokens[k].text);
                            }
                        }
                        if (asyncResetKey && std::ranges::find(frame.condKeys, *asyncResetKey) != frame.condKeys.end()) {
                            frame.isResetCond = true;
                        } else if (isSequential && frame.condKeys.size() == 1 && isResetLikeName(frame.condKeys[0])) {
                            frame.isResetCond = true;
                            unit.resetKeys.insert(frame.condKeys[0]);
                        }
                        const std::size_t thenStart = (cEnd < sEnd) ? cEnd + 1 : sEnd;
                        const std::size_t thenEnd = findVerilogStatementEnd(tokens, thenStart, sEnd);
                        condStack.push_back(frame);
                        unit.maxBranchDepth = std::max(unit.maxBranchDepth, condStack.size());
                        walkStmt(thenStart, thenEnd);
                        condStack.pop_back();
                        p = thenEnd;
                        if (p < sEnd && tokens[p].text == "else") {
                            const std::size_t elseStart = p + 1;
                            const std::size_t elseEnd = findVerilogStatementEnd(tokens, elseStart, sEnd);
                            CondFrame elseFrame = frame;
                            elseFrame.isResetCond = false;
                            elseFrame.isElseBranch = true;
                            condStack.push_back(elseFrame);
                            walkStmt(elseStart, elseEnd);
                            condStack.pop_back();
                            p = elseEnd;
                        }
                        continue;
                    }
                    if (tw == "case" || tw == "casex" || tw == "casez") {
                        const std::size_t caseEnd = findVerilogStatementEnd(tokens, p, sEnd);
                        std::size_t cStart = p + 1;
                        std::size_t cEnd = cStart;
                        if (cStart < caseEnd && tokens[cStart].text == "(") {
                            cEnd = (idx.closeDelim[cStart] < caseEnd)
                                ? idx.closeDelim[cStart] : skipBalanced(tokens, cStart, caseEnd) - 1;
                        }
                        CondFrame frame;
                        for (std::size_t k = cStart + 1; k < cEnd; ++k) {
                            if (isCombOperator(tokens[k].text, false)) frame.condIsCombExpr = true;
                            if (tokens[k].kind == parser::HdlTokenKind::Identifier &&
                                !isVerilogKeyword(tokens[k].text) && !unit.constants.contains(tokens[k].text)) {
                                frame.condKeys.push_back(tokens[k].text);
                            }
                        }
                        condStack.push_back(frame);
                        unit.maxBranchDepth = std::max(unit.maxBranchDepth, condStack.size());
                        std::size_t k = (cEnd < caseEnd) ? cEnd + 1 : caseEnd;
                        const std::size_t innerEnd = (caseEnd > 0 && tokens[caseEnd - 1].text == "endcase")
                            ? caseEnd - 1 : caseEnd;
                        while (k < innerEnd) {
                            // Find ':' ending case item label
                            int par = 0, brk = 0;
                            std::size_t colon = k;
                            while (colon < innerEnd) {
                                if (tokens[colon].text == "(") ++par;
                                else if (tokens[colon].text == ")" && par > 0) --par;
                                else if (tokens[colon].text == "[") ++brk;
                                else if (tokens[colon].text == "]" && brk > 0) --brk;
                                else if (tokens[colon].text == ":" && par == 0 && brk == 0) break;
                                ++colon;
                            }
                            if (colon >= innerEnd) break;
                            const std::size_t armStart = colon + 1;
                            const std::size_t armEnd = findVerilogStatementEnd(tokens, armStart, innerEnd);
                            walkStmt(armStart, armEnd);
                            k = armEnd;
                        }
                        condStack.pop_back();
                        p = caseEnd;
                        continue;
                    }
                    if (tw == "for" || tw == "while" || tw == "repeat") {
                        std::size_t bStart = p + 1;
                        if (bStart < sEnd && tokens[bStart].text == "(")
                            bStart = skipBalanced(tokens, bStart, sEnd);
                        const std::size_t bEnd = findVerilogStatementEnd(tokens, bStart, sEnd);
                        walkStmt(bStart, bEnd);
                        p = bEnd;
                        continue;
                    }
                    // Simple statement ending with ';'
                    const std::size_t stmtEnd = findVerilogStatementEnd(tokens, p, sEnd);
                    // Look for top-level '=' or '<='
                    std::size_t assignOp = stmtEnd;
                    int par = 0, brk = 0, brc = 0;
                    for (std::size_t k = p; k < stmtEnd; ++k) {
                        const auto& s = tokens[k].text;
                        if (s == "(") ++par;
                        else if (s == ")" && par > 0) --par;
                        else if (s == "[") ++brk;
                        else if (s == "]" && brk > 0) --brk;
                        else if (s == "{") ++brc;
                        else if (s == "}" && brc > 0) --brc;
                        else if ((s == "=" || s == "<=") && par == 0 && brk == 0 && brc == 0) {
                            assignOp = k;
                            break;
                        }
                    }
                    if (assignOp < stmtEnd && assignOp > p) {
                        const std::size_t rhsEnd = (stmtEnd > 0 && tokens[stmtEnd - 1].text == ";")
                            ? stmtEnd - 1 : stmtEnd;
                        AssignmentIr asg;
                        asg.lhsBegin = p;
                        asg.lhsEnd = assignOp;
                        asg.rhsBegin = assignOp + 1;
                        asg.rhsEnd = rhsEnd;
                        asg.isNonBlocking = (tokens[assignOp].text == "<=");
                        asg.insideAlways = true;
                        asg.location = {unit.source->path(), tokens[p].line, tokens[p].column, tokens[p].offset};
                        if (tokens[p].kind == parser::HdlTokenKind::Identifier && !isVerilogKeyword(tokens[p].text)) {
                            asg.targetName = tokens[p].text;
                            asg.targetKey = tokens[p].text;
                        }
                        bool inReset = false;
                        bool hasNonResetControl = false;
                        for (const auto& cf : condStack) {
                            if (cf.isResetCond) inReset = true;
                            else if (!cf.condKeys.empty()) {
                                hasNonResetControl = true;
                                if (cf.condIsCombExpr) asg.tristateEnableIsCombExpr = true;
                                for (const auto& ck : cf.condKeys) asg.tristateEnableKeys.push_back(ck);
                            }
                        }
                        asg.insideResetBranch = inReset;
                        asg.insideIfCondition = !condStack.empty();

                        for (std::size_t k = asg.rhsBegin; k < asg.rhsEnd; ++k) {
                            if (exprTokenHasZ(tokens[k], false)) asg.drivesZ = true;
                            if (isCombOperator(tokens[k].text, false)) asg.rhsIsCombExpr = true;
                            if (tokens[k].kind == parser::HdlTokenKind::Identifier &&
                                !isVerilogKeyword(tokens[k].text) && !unit.constants.contains(tokens[k].text)) {
                                asg.rhsKeys.push_back(tokens[k].text);
                            }
                        }

                        if (isSequential && !asg.targetKey.empty() && !clockKey.empty()) {
                            unit.registerClockDomain[asg.targetKey] = {clockKey, risingEdge};
                            auto& reg = blockRegs[asg.targetKey];
                            if (reg.regKey.empty()) {
                                reg.regKey = asg.targetKey;
                                reg.regName = asg.targetName;
                                reg.clockKey = clockKey;
                                reg.clockName = clockKey;
                                reg.risingEdge = risingEdge;
                                reg.resetKey = asyncResetKey;
                                reg.asyncReset = asyncResetKey.has_value();
                                reg.resetActiveHigh = asyncResetHigh;
                                reg.location = asg.location;
                            }
                            if (inReset) {
                                assignedInReset.insert(asg.targetKey);
                            } else {
                                assignedInNonReset.insert(asg.targetKey);
                                // Check for single-signal direct transfer vs combinational RHS
                                if (asg.rhsIsCombExpr) reg.rhsHasCombLogic = true;
                                const bool isPureShiftConcat = !asg.rhsIsCombExpr && !hasNonResetControl &&
                                    asg.rhsBegin < tokens.size() && tokens[asg.rhsBegin].text == "{" &&
                                    asg.rhsKeys.size() == 2 &&
                                    ((asg.rhsKeys[0] == asg.targetKey && asg.rhsKeys[1] != asg.targetKey) ||
                                     (asg.rhsKeys[1] == asg.targetKey && asg.rhsKeys[0] != asg.targetKey));
                                if (isPureShiftConcat) {
                                    reg.isShiftRegisterSync = true;
                                }
                                for (const auto& rk : asg.rhsKeys) {
                                    reg.dataSourceKeys.push_back(rk);
                                    if (rk == asg.targetKey && !isPureShiftConcat) reg.hasEnableFeedback = true;
                                }
                                if (hasNonResetControl) {
                                    // Gated update `if (en) q <= d;` without unconditional overwrite creates feedback mux
                                    for (const auto& cf : condStack) {
                                        if (!cf.isResetCond && !cf.condKeys.empty()) {
                                            for (const auto& ck : cf.condKeys) reg.controlKeys.push_back(ck);
                                        }
                                    }
                                    const bool innermostIsElse = !condStack.empty() && condStack.back().isElseBranch;
                                    // Check whether the innermost non-reset condition is an `if` (not an `else` of reset)
                                    bool hasInnerNonResetIf = false;
                                    for (const auto& cf : condStack) {
                                        if (!cf.isResetCond && !cf.isElseBranch && !cf.condKeys.empty()) {
                                            hasInnerNonResetIf = true;
                                        }
                                    }
                                    if (hasInnerNonResetIf && !innermostIsElse) {
                                        reg.hasEnableFeedback = true;
                                    }
                                }
                                if (!asg.rhsIsCombExpr && asg.rhsKeys.size() == 1 && asg.rhsKeys[0] != asg.targetKey &&
                                    reg.directSourceKey.empty()) {
                                    reg.directFromSingleSignal = true;
                                    reg.directSourceKey = asg.rhsKeys[0];
                                } else if (asg.rhsKeys.size() > 1 || asg.rhsIsCombExpr) {
                                    reg.directFromSingleSignal = false;
                                }
                            }
                        }
                        unit.proceduralAssignments.push_back(std::move(asg));
                    }
                    p = (stmtEnd > p) ? stmtEnd : p + 1;
                }
            };

            walkStmt(bodyStart, bodyEnd);
            for (auto& [k, reg] : blockRegs) {
                // If an always block has `if (!rst_n) sync1 <= 0; else sync1 <= d;`, the `else` of reset
                // is NOT a data-enable mux! Only non-reset `if`/`case` creates feedback.
                // Check: condStack for `else` of `if (!rst_n)` had `condKeys = {rst_n}` and `isElseBranch = true`.
                bool onlyResetControl = true;
                for (const auto& ck : reg.controlKeys) {
                    if ((!asyncResetKey || ck != *asyncResetKey) && !isResetLikeName(ck)) {
                        onlyResetControl = false;
                        break;
                    }
                }
                if (onlyResetControl && std::ranges::find(reg.dataSourceKeys, reg.regKey) == reg.dataSourceKeys.end()) {
                    reg.hasEnableFeedback = false;
                }
                unit.registers.push_back(std::move(reg));
            }

            i = (bodyEnd > i) ? bodyEnd - 1 : i;
            continue;
        }

        // Module instantiation: Target [#(...)] InstName ( .port(sig), ... );
        if (tokens[i].kind == parser::HdlTokenKind::Identifier && !isVerilogKeyword(w) &&
            (i == cursor || tokens[i - 1].text == ";" || tokens[i - 1].text == "begin" ||
             tokens[i - 1].text == "end" || tokens[i - 1].text == "generate" ||
             tokens[i - 1].text == "endgenerate" ||
             (i >= 2 && tokens[i - 2].text == ":"))) {
            std::size_t j = i + 1;
            std::map<std::string, std::int64_t> overrides;
            if (j < end && tokens[j].text == "#") {
                ++j;
                if (j < end && tokens[j].text == "(") {
                    const std::size_t pClose = (idx.closeDelim[j] < end)
                        ? idx.closeDelim[j] : skipBalanced(tokens, j, end) - 1;
                    // Parse named parameter overrides `.P(val)`
                    for (std::size_t k = j + 1; k + 3 < pClose; ++k) {
                        if (tokens[k].text == "." &&
                            tokens[k + 1].kind == parser::HdlTokenKind::Identifier &&
                            tokens[k + 2].text == "(") {
                            const std::size_t vClose = (idx.closeDelim[k + 2] < pClose)
                                ? idx.closeDelim[k + 2] : skipBalanced(tokens, k + 2, pClose) - 1;
                            if (auto val = evaluateConstExpr(tokens, k + 3, vClose, unit.constants, false)) {
                                overrides[tokens[k + 1].text] = *val;
                            }
                            k = vClose;
                        }
                    }
                    j = pClose + 1;
                }
            }
            if (j + 1 < end && tokens[j].kind == parser::HdlTokenKind::Identifier &&
                !isVerilogKeyword(tokens[j].text) && tokens[j + 1].text == "(") {
                const std::size_t instNameIdx = j;
                const std::size_t pOpen = j + 1;
                const std::size_t pClose = (idx.closeDelim[pOpen] < end)
                    ? idx.closeDelim[pOpen] : skipBalanced(tokens, pOpen, end) - 1;
                if (pClose + 1 < end && tokens[pClose + 1].text == ";") {
                    InstanceIr inst;
                    inst.target = w;
                    inst.targetKey = w;
                    inst.name = tokens[instNameIdx].text;
                    inst.isClockBufferPrimitive = isClockBufferTarget(w);
                    inst.isClockGenPrimitive = isClockGenTarget(w);
                    inst.paramOverrides = std::move(overrides);
                    inst.location = {unit.source->path(), tokens[instNameIdx].line, tokens[instNameIdx].column, tokens[instNameIdx].offset};

                    // Extract named port bindings `.formal(actual)` and positional bindings.
                    for (std::size_t k = pOpen + 1; k < pClose; ++k) {
                        if (tokens[k].text == "." && k + 2 < pClose &&
                            tokens[k + 1].kind == parser::HdlTokenKind::Identifier &&
                            tokens[k + 2].text == "(") {
                            const std::string formal = tokens[k + 1].text;
                            const std::size_t aClose = (idx.closeDelim[k + 2] < pClose)
                                ? idx.closeDelim[k + 2] : skipBalanced(tokens, k + 2, pClose) - 1;
                            for (std::size_t a = k + 3; a < aClose; ++a) {
                                if (tokens[a].kind == parser::HdlTokenKind::Identifier &&
                                    !isVerilogKeyword(tokens[a].text) && !unit.constants.contains(tokens[a].text)) {
                                    inst.portBindings.emplace_back(formal, tokens[a].text);
                                    if (inst.isClockBufferPrimitive &&
                                        (asciiEqualInsensitive(formal, "O") || asciiEqualInsensitive(formal, "Y") ||
                                         asciiEqualInsensitive(formal, "OUTCLK") || asciiEqualInsensitive(formal, "GL"))) {
                                        unit.bufferedClockNets.insert(tokens[a].text);
                                    }
                                }
                            }
                            k = aClose;
                        } else if (tokens[k].kind == parser::HdlTokenKind::Identifier &&
                                   !isVerilogKeyword(tokens[k].text) && !unit.constants.contains(tokens[k].text)) {
                            inst.portBindings.emplace_back("", tokens[k].text);
                        }
                    }
                    unit.instances.push_back(std::move(inst));
                    i = pClose + 1;
                    continue;
                }
            }
        }
    }

    // 3. Extract Verilog FSMs (1-process, 2-process, 3-process) for encoding Hamming distance & reachability.
    for (std::size_t i = cursor; i + 3 < end; ++i) {
        if (tokens[i].text != "case" || tokens[i + 1].text != "(") continue;
        const std::size_t selClose = (idx.closeDelim[i + 1] < end)
            ? idx.closeDelim[i + 1] : skipBalanced(tokens, i + 1, end) - 1;
        if (selClose != i + 3 || tokens[i + 2].kind != parser::HdlTokenKind::Identifier) continue;
        const std::string stateVar = tokens[i + 2].text;
        const auto sigIt = unit.signals.find(stateVar);
        if (sigIt == unit.signals.end() || !sigIt->second.width || *sigIt->second.width < 2) continue;

        const std::size_t caseEnd = findVerilogStatementEnd(tokens, i, end);
        const std::size_t innerEnd = (caseEnd > 0 && tokens[caseEnd - 1].text == "endcase") ? caseEnd - 1 : caseEnd;

        // Collect state labels that resolve to declared parameters/localparams
        FsmIr fsm;
        fsm.stateSignal = stateVar;
        fsm.unitName = unit.name;
        fsm.stateDeclLocation = sigIt->second.location;
        fsm.caseLocation = {unit.source->path(), tokens[i].line, tokens[i].column, tokens[i].offset};
        if (sigIt->second.isEnum) {
            fsm.isEnumType = true;
            if (const auto eIt = svEnumTypes.find(sigIt->second.typeName); eIt != svEnumTypes.end()) {
                for (const auto& [lit, val] : eIt->second.literals) {
                    fsm.declaredStates.insert(lit);
                    fsm.stateEncodings[lit] = val;
                }
            }
        }

        std::string detectedNextState;
        std::size_t k = selClose + 1;
        while (k < innerEnd) {
            int par = 0, brk = 0;
            std::size_t colon = k;
            while (colon < innerEnd) {
                if (tokens[colon].text == "(") ++par;
                else if (tokens[colon].text == ")" && par > 0) --par;
                else if (tokens[colon].text == "[") ++brk;
                else if (tokens[colon].text == "]" && brk > 0) --brk;
                else if (tokens[colon].text == ":" && par == 0 && brk == 0) break;
                ++colon;
            }
            if (colon >= innerEnd) break;
            const std::size_t armStart = colon + 1;
            const std::size_t armEnd = findVerilogStatementEnd(tokens, armStart, innerEnd);

            bool isDefault = (colon == k + 1 && tokens[k].text == "default");
            std::vector<std::string> fromLabels;
            if (isDefault) {
                fsm.hasDefaultBranch = true;
            } else {
                for (std::size_t l = k; l < colon; ++l) {
                    if (tokens[l].kind == parser::HdlTokenKind::Identifier && unit.constants.contains(tokens[l].text)) {
                        fromLabels.push_back(tokens[l].text);
                        fsm.declaredStates.insert(tokens[l].text);
                        fsm.stateEncodings[tokens[l].text] = unit.constants[tokens[l].text];
                    }
                }
            }

            // Recursively walk the case arm to capture real transition conditions
            // (if / else if / else, nested case, and ternary `cond ? S_A : S_B`).
            auto recordStateTarget = [&](const std::string& targetState,
                                         const parser::HdlToken& tok,
                                         const std::string& lhs,
                                         const std::vector<std::string>& conds) {
                fsm.stateEncodings[targetState] = unit.constants[targetState];
                if (detectedNextState.empty() && lhs != stateVar) detectedNextState = lhs;
                if (isDefault) {
                    fsm.defaultResetsToSafeState = true;
                } else {
                    const std::string condText = joinFsmConditions(conds, false);
                    for (const auto& from : fromLabels) {
                        fsm.transitions.push_back({from, targetState, condText,
                            {unit.source->path(), tok.line, tok.column, tok.offset}});
                    }
                }
            };

            std::function<void(std::size_t, std::size_t, const std::string&, std::vector<std::string>&)>
            walkStateRhs = [&](std::size_t rBegin, std::size_t rEnd,
                               const std::string& lhs, std::vector<std::string>& conds) {
                while (rBegin + 1 < rEnd && tokens[rBegin].text == "(" && tokens[rEnd - 1].text == ")") {
                    int d = 0; bool wraps = true;
                    for (std::size_t q = rBegin; q < rEnd; ++q) {
                        if (tokens[q].text == "(") ++d;
                        else if (tokens[q].text == ")") { if (--d == 0 && q + 1 < rEnd) { wraps = false; break; } }
                    }
                    if (wraps) { ++rBegin; --rEnd; } else break;
                }
                // Check for top-level ternary `cond ? trueExpr : falseExpr`
                int par = 0, brk = 0;
                std::size_t qPos = rEnd;
                for (std::size_t q = rBegin; q < rEnd; ++q) {
                    if (tokens[q].text == "(") ++par;
                    else if (tokens[q].text == ")" && par > 0) --par;
                    else if (tokens[q].text == "[") ++brk;
                    else if (tokens[q].text == "]" && brk > 0) --brk;
                    else if (tokens[q].text == "?" && par == 0 && brk == 0) { qPos = q; break; }
                }
                if (qPos < rEnd) {
                    int qDepth = 0;
                    par = 0; brk = 0;
                    std::size_t cPos = rEnd;
                    for (std::size_t q = qPos + 1; q < rEnd; ++q) {
                        if (tokens[q].text == "(") ++par;
                        else if (tokens[q].text == ")" && par > 0) --par;
                        else if (tokens[q].text == "[") ++brk;
                        else if (tokens[q].text == "]" && brk > 0) --brk;
                        else if (tokens[q].text == "?" && par == 0 && brk == 0) ++qDepth;
                        else if (tokens[q].text == ":" && par == 0 && brk == 0) {
                            if (qDepth == 0) { cPos = q; break; }
                            --qDepth;
                        }
                    }
                    if (cPos < rEnd) {
                        const std::string tCond = formatFsmConditionExpr(tokens, rBegin, qPos);
                        conds.push_back(tCond);
                        walkStateRhs(qPos + 1, cPos, lhs, conds);
                        conds.pop_back();
                        conds.push_back(negateFsmCondition(tCond, false));
                        walkStateRhs(cPos + 1, rEnd, lhs, conds);
                        conds.pop_back();
                        return;
                    }
                }
                for (std::size_t r = rBegin; r < rEnd; ++r) {
                    if (tokens[r].kind == parser::HdlTokenKind::Identifier &&
                        unit.constants.contains(tokens[r].text)) {
                        recordStateTarget(tokens[r].text, tokens[r], lhs, conds);
                    }
                }
            };

            std::function<void(std::size_t, std::size_t, std::vector<std::string>&)>
            walkFsmArm = [&](std::size_t sBegin, std::size_t sEnd, std::vector<std::string>& conds) {
                std::size_t p = sBegin;
                while (p < sEnd) {
                    const auto& tw = tokens[p].text;
                    if (tw == "begin") {
                        std::size_t inner = p + 1;
                        if (inner + 1 < sEnd && tokens[inner].text == ":") inner += 2;
                        const std::size_t blkEnd = findVerilogStatementEnd(tokens, p, sEnd);
                        const std::size_t inEnd = (blkEnd > 0 && tokens[blkEnd - 1].text == "end") ? blkEnd - 1 : blkEnd;
                        walkFsmArm(inner, inEnd, conds);
                        p = blkEnd;
                        continue;
                    }
                    if (tw == "if") {
                        // Walk entire `if (...) ... else if (...) ... else ...` chain cleanly
                        std::size_t branchCount = 0;
                        std::string firstCond;
                        std::size_t cur = p;
                        while (cur < sEnd && tokens[cur].text == "if") {
                            std::size_t cStart = cur + 1;
                            std::size_t cEnd = cStart;
                            if (cStart < sEnd && tokens[cStart].text == "(") {
                                cEnd = (idx.closeDelim[cStart] < sEnd)
                                    ? idx.closeDelim[cStart] : skipBalanced(tokens, cStart, sEnd) - 1;
                            }
                            const std::string cExpr = (cStart + 1 < cEnd)
                                ? formatFsmConditionExpr(tokens, cStart + 1, cEnd) : std::string{};
                            if (branchCount == 0) firstCond = cExpr;
                            ++branchCount;
                            const std::size_t thenStart = (cEnd < sEnd) ? cEnd + 1 : sEnd;
                            const std::size_t thenEnd = findVerilogStatementEnd(tokens, thenStart, sEnd);
                            conds.push_back(cExpr);
                            walkFsmArm(thenStart, thenEnd, conds);
                            conds.pop_back();
                            cur = thenEnd;
                            if (cur < sEnd && tokens[cur].text == "else") {
                                if (cur + 1 < sEnd && tokens[cur + 1].text == "if") {
                                    cur = cur + 1;
                                    continue;
                                }
                                const std::size_t elseStart = cur + 1;
                                const std::size_t elseEnd = findVerilogStatementEnd(tokens, elseStart, sEnd);
                                conds.push_back(branchCount == 1
                                    ? negateFsmCondition(firstCond, false)
                                    : std::string("else"));
                                walkFsmArm(elseStart, elseEnd, conds);
                                conds.pop_back();
                                cur = elseEnd;
                            }
                            break;
                        }
                        p = cur;
                        continue;
                    }
                    if ((tw == "case" || tw == "casex" || tw == "casez") && p + 1 < sEnd && tokens[p + 1].text == "(") {
                        const std::size_t cEnd = (idx.closeDelim[p + 1] < sEnd)
                            ? idx.closeDelim[p + 1] : skipBalanced(tokens, p + 1, sEnd) - 1;
                        const std::string selExpr = formatFsmConditionExpr(tokens, p + 2, cEnd);
                        const std::size_t nCaseEnd = findVerilogStatementEnd(tokens, p, sEnd);
                        const std::size_t nInner = (nCaseEnd > 0 && tokens[nCaseEnd - 1].text == "endcase")
                            ? nCaseEnd - 1 : nCaseEnd;
                        std::size_t nk = cEnd + 1;
                        while (nk < nInner) {
                            int pp = 0, bb = 0;
                            std::size_t nCol = nk;
                            while (nCol < nInner) {
                                if (tokens[nCol].text == "(") ++pp;
                                else if (tokens[nCol].text == ")" && pp > 0) --pp;
                                else if (tokens[nCol].text == "[") ++bb;
                                else if (tokens[nCol].text == "]" && bb > 0) --bb;
                                else if (tokens[nCol].text == ":" && pp == 0 && bb == 0) break;
                                ++nCol;
                            }
                            if (nCol >= nInner) break;
                            const std::string lblExpr = formatFsmConditionExpr(tokens, nk, nCol);
                            const std::size_t nArmStart = nCol + 1;
                            const std::size_t nArmEnd = findVerilogStatementEnd(tokens, nArmStart, nInner);
                            conds.push_back(lblExpr == "default" ? std::string("default")
                                                                 : (selExpr + " == " + lblExpr));
                            walkFsmArm(nArmStart, nArmEnd, conds);
                            conds.pop_back();
                            nk = nArmEnd;
                        }
                        p = nCaseEnd;
                        continue;
                    }
                    if (tokens[p].kind == parser::HdlTokenKind::Identifier &&
                        p + 2 < sEnd && (tokens[p + 1].text == "=" || tokens[p + 1].text == "<=")) {
                        const std::string& lhs = tokens[p].text;
                        std::size_t rhsEnd = p + 2;
                        while (rhsEnd < sEnd && tokens[rhsEnd].text != ";") ++rhsEnd;
                        const bool isStateTarget = (lhs == stateVar) ||
                            (lhs.find("next") != std::string::npos || lhs.find("nxt") != std::string::npos ||
                             lhs.find("state") != std::string::npos || lhs.find("st_") != std::string::npos);
                        if (isStateTarget) {
                            walkStateRhs(p + 2, rhsEnd, lhs, conds);
                        }
                        p = (rhsEnd < sEnd) ? rhsEnd + 1 : sEnd;
                        continue;
                    }
                    ++p;
                }
            };
            std::vector<std::string> armConds;
            walkFsmArm(armStart, armEnd, armConds);
            k = armEnd;
        }
        fsm.nextStateSignal = detectedNextState.empty() ? stateVar : detectedNextState;
        // Identify initial state(s) from reset branch assignments to stateVar
        for (const auto& asg : unit.proceduralAssignments) {
            if (!asg.insideResetBranch || asg.targetKey != stateVar) continue;
            for (std::size_t r = asg.rhsBegin; r < asg.rhsEnd && r < tokens.size(); ++r) {
                if (tokens[r].kind == parser::HdlTokenKind::Identifier &&
                    fsm.stateEncodings.contains(tokens[r].text)) {
                    fsm.initialStates.insert(tokens[r].text);
                }
            }
        }
        if (fsm.stateEncodings.size() >= 3 && !fsm.transitions.empty()) {
            unit.fsms.push_back(std::move(fsm));
        }
    }

    computeCombinationalReachability(unit);
    detectVerifiedResetBridges(unit);
}

void parseVhdlUnit(UnitIr& unit, const TokenIndex& idx,
                   const std::map<std::string, std::int64_t>& pkgConstants,
                   const std::map<std::string, std::set<std::string>>& pkgEnums) {
    const auto& tokens = *unit.tokens;
    const std::size_t begin = unit.beginToken;
    const std::size_t end = unit.endToken;
    unit.constants = pkgConstants;

    // Track local enum types & attributes (e.g., attribute syn_encoding / fsm_safe_state).
    std::map<std::string, std::set<std::string>> enumTypes = pkgEnums;
    std::set<std::string> safeAttributedTargets; // lowered type or signal names

    // 1. Scan declarations (generic, port, constant, type, signal, attribute) in entity + architecture declarative part.
    for (std::size_t i = begin; i < end; ++i) {
        const auto w = idx.tokenKey(i);

        // attribute syn_encoding of <target> : type/signal is "...safe...";
        if (w == "attribute" && i + 4 < end) {
            const auto attrName = idx.tokenKey(i + 1);
            if (idx.isWord(i + 2, "of") &&
                (attrName == "syn_encoding" || attrName == "fsm_safe_state" || attrName == "fsm_encoding")) {
                const auto targetName = std::string(idx.tokenKey(i + 3));
                std::size_t semi = i + 4;
                while (semi < end && tokens[semi].text != ";") ++semi;
                for (std::size_t k = i + 4; k < semi; ++k) {
                    if (tokens[k].kind == parser::HdlTokenKind::String &&
                        asciiContainsInsensitive(tokens[k].text, "safe")) {
                        safeAttributedTargets.insert(targetName);
                    }
                }
                i = semi;
                continue;
            }
        }

        // type T_state is (S_IDLE, S_RUN, ...);
        if (w == "type" && i + 3 < end && idx.isWord(i + 2, "is") && tokens[i + 3].text == "(") {
            const std::string tName = std::string(idx.tokenKey(i + 1));
            const std::size_t closeP = (idx.closeDelim[i + 3] < end)
                ? idx.closeDelim[i + 3] : skipBalanced(tokens, i + 3, end) - 1;
            std::set<std::string> lits;
            std::int64_t ord = 0;
            for (std::size_t k = i + 4; k < closeP; ++k) {
                if (tokens[k].kind == parser::HdlTokenKind::Identifier) {
                    const auto litKey = std::string(idx.tokenKey(k));
                    lits.insert(litKey);
                    unit.constants[litKey] = ord++;
                }
            }
            if (!lits.empty()) enumTypes[tName] = std::move(lits);
            i = closeP;
            continue;
        }

        // constant C_NAME : integer := expr;
        if (w == "constant" && i + 3 < end && tokens[i + 1].kind == parser::HdlTokenKind::Identifier) {
            const std::string cname = std::string(idx.tokenKey(i + 1));
            std::size_t semi = i + 2;
            std::size_t assignTok = end;
            while (semi < end && tokens[semi].text != ";") {
                if (tokens[semi].text == ":=" && assignTok == end) assignTok = semi;
                ++semi;
            }
            if (assignTok < semi) {
                if (auto val = evaluateConstExpr(tokens, assignTok + 1, semi, unit.constants, true)) {
                    unit.constants[cname] = *val;
                }
            }
            i = semi;
            continue;
        }

        // generic ( ... );
        if (w == "generic" && i + 1 < end && tokens[i + 1].text == "(" &&
            (i + 2 >= end || !idx.isWord(i + 1, "map"))) {
            const std::size_t closeP = (idx.closeDelim[i + 1] < end)
                ? idx.closeDelim[i + 1] : skipBalanced(tokens, i + 1, end) - 1;
            std::size_t k = i + 2;
            while (k < closeP) {
                std::size_t itemEnd = k;
                int p = 0;
                while (itemEnd < closeP) {
                    if (tokens[itemEnd].text == "(") ++p;
                    else if (tokens[itemEnd].text == ")" && p > 0) --p;
                    else if (tokens[itemEnd].text == ";" && p == 0) break;
                    ++itemEnd;
                }
                std::size_t assignTok = itemEnd;
                for (std::size_t m = k; m < itemEnd; ++m) {
                    if (tokens[m].text == ":=") { assignTok = m; break; }
                }
                if (assignTok < itemEnd && tokens[k].kind == parser::HdlTokenKind::Identifier) {
                    if (auto val = evaluateConstExpr(tokens, assignTok + 1, itemEnd, unit.constants, true)) {
                        unit.constants[std::string(idx.tokenKey(k))] = *val;
                    }
                }
                k = itemEnd + 1;
            }
            i = closeP;
            continue;
        }

        // port ( ... );  or signal a, b : type;
        auto parseVhdlType = [&](std::size_t tBegin, std::size_t tEnd, SignalDeclIr& decl) {
            if (tBegin >= tEnd) return;
            const auto baseType = std::string(idx.tokenKey(tBegin));
            decl.typeName = baseType;
            if (baseType == "signed") decl.isSigned = true;
            if (enumTypes.contains(baseType)) {
                decl.isEnum = true;
                decl.width = std::max<std::size_t>(1, std::bit_width(enumTypes[baseType].size()));
            }
            if (baseType == "std_logic" || baseType == "std_ulogic" || baseType == "bit" || baseType == "boolean") {
                decl.width = 1;
                return;
            }
            if (tBegin + 1 < tEnd && tokens[tBegin + 1].text == "(") {
                const std::size_t rClose = (idx.closeDelim[tBegin + 1] < tEnd)
                    ? idx.closeDelim[tBegin + 1] : skipBalanced(tokens, tBegin + 1, tEnd) - 1;
                std::size_t dirTok = rClose;
                for (std::size_t r = tBegin + 2; r < rClose; ++r) {
                    if (idx.isWord(r, "downto") || idx.isWord(r, "to")) { dirTok = r; break; }
                }
                if (dirTok < rClose) {
                    auto lhs = evaluateConstExpr(tokens, tBegin + 2, dirTok, unit.constants, true);
                    auto rhs = evaluateConstExpr(tokens, dirTok + 1, rClose, unit.constants, true);
                    if (lhs && rhs) {
                        decl.msb = *lhs;
                        decl.lsb = *rhs;
                        decl.width = static_cast<std::size_t>(std::abs(*lhs - *rhs) + 1);
                    }
                }
            }
        };

        if (w == "port" && i + 1 < end && tokens[i + 1].text == "(" &&
            (i == begin || !idx.isWord(i + 1, "map"))) {
            const std::size_t closeP = (idx.closeDelim[i + 1] < end)
                ? idx.closeDelim[i + 1] : skipBalanced(tokens, i + 1, end) - 1;
            std::size_t k = i + 2;
            while (k < closeP) {
                std::size_t itemEnd = k;
                int p = 0;
                while (itemEnd < closeP) {
                    if (tokens[itemEnd].text == "(") ++p;
                    else if (tokens[itemEnd].text == ")" && p > 0) --p;
                    else if (tokens[itemEnd].text == ";" && p == 0) break;
                    ++itemEnd;
                }
                std::size_t colon = k;
                while (colon < itemEnd && tokens[colon].text != ":") ++colon;
                if (colon + 2 < itemEnd) {
                    const auto dirWord = idx.tokenKey(colon + 1);
                    parser::PortDirection dir = parser::PortDirection::Unknown;
                    std::size_t typeStart = colon + 1;
                    if (dirWord == "in") { dir = parser::PortDirection::Input; typeStart = colon + 2; }
                    else if (dirWord == "out" || dirWord == "buffer") { dir = parser::PortDirection::Output; typeStart = colon + 2; }
                    else if (dirWord == "inout") { dir = parser::PortDirection::Inout; typeStart = colon + 2; }
                    for (std::size_t n = k; n < colon; ++n) {
                        if (tokens[n].kind != parser::HdlTokenKind::Identifier) continue;
                        const auto key = std::string(idx.tokenKey(n));
                        auto& sig = unit.signals[key];
                        sig.name = tokens[n].text;
                        sig.key = key;
                        sig.isPort = true;
                        sig.portDirection = dir;
                        sig.location = {unit.source->path(), tokens[n].line, tokens[n].column, tokens[n].offset};
                        parseVhdlType(typeStart, itemEnd, sig);
                    }
                }
                k = itemEnd + 1;
            }
            i = closeP;
            continue;
        }

        if (w == "signal" && i + 3 < end) {
            std::size_t semi = i + 1;
            while (semi < end && tokens[semi].text != ";") ++semi;
            std::size_t colon = i + 1;
            while (colon < semi && tokens[colon].text != ":") ++colon;
            if (colon + 1 < semi) {
                for (std::size_t n = i + 1; n < colon; ++n) {
                    if (tokens[n].kind != parser::HdlTokenKind::Identifier) continue;
                    const auto key = std::string(idx.tokenKey(n));
                    auto& sig = unit.signals[key];
                    sig.name = tokens[n].text;
                    sig.key = key;
                    sig.location = {unit.source->path(), tokens[n].line, tokens[n].column, tokens[n].offset};
                    parseVhdlType(colon + 1, semi, sig);
                }
            }
            i = semi;
            continue;
        }
    }

    // 2. Locate architecture body `begin ... end architecture;`
    std::size_t archBegin = end;
    for (std::size_t i = begin; i + 2 < end; ++i) {
        if (idx.isWord(i, "architecture") && (i == begin || !idx.isWord(i - 1, "end"))) {
            // Find matching architecture begin (skipping function/procedure bodies)
            int subDepth = 0;
            for (std::size_t k = i + 3; k < end; ++k) {
                const auto kw = idx.tokenKey(k);
                if (kw == "end" && k + 1 < end && (idx.isWord(k + 1, "function") || idx.isWord(k + 1, "procedure"))) {
                    if (subDepth > 0) --subDepth;
                    ++k;
                    continue;
                }
                if (kw == "function" || kw == "procedure") {
                    // Check if it's a body (has `is` before `;`)
                    for (std::size_t m = k + 1; m < end; ++m) {
                        if (tokens[m].text == ";") break;
                        if (idx.isWord(m, "is")) { ++subDepth; break; }
                    }
                    continue;
                }
                if (kw == "begin" && subDepth == 0) { archBegin = k + 1; break; }
            }
            break;
        }
    }
    if (archBegin >= end) return;

    // 3. Parse concurrent statements (port map instances, concurrent assignments including when..else latches, and processes).
    std::size_t i = archBegin;
    while (i < end) {
        const auto w = idx.tokenKey(i);
        if (w == "end" && i + 1 < end &&
            (idx.isWord(i + 1, "architecture") || tokens[i + 1].text == ";" || idx.isWord(i + 1, unit.key))) {
            break;
        }
        // Skip generate/block headers while still visiting their interior!
        if (w == "generate" || w == "block") { ++i; continue; }
        if (w == "end" && i + 1 < end && (idx.isWord(i + 1, "generate") || idx.isWord(i + 1, "block"))) {
            i += 2;
            if (i < end && tokens[i].kind == parser::HdlTokenKind::Identifier) ++i;
            if (i < end && tokens[i].text == ";") ++i;
            continue;
        }

        // Process statement (optionally preceded by `label :`)
        std::size_t procPos = i;
        if (tokens[i].kind == parser::HdlTokenKind::Identifier && i + 2 < end &&
            tokens[i + 1].text == ":" && idx.isWord(i + 2, "process")) {
            procPos = i + 2;
        }
        if (idx.isWord(procPos, "process") && (procPos == begin || !idx.isWord(procPos - 1, "end"))) {
            std::size_t procEnd = procPos + 1;
            while (procEnd + 1 < end && !(idx.isWord(procEnd, "end") && idx.isWord(procEnd + 1, "process"))) ++procEnd;
            if (procEnd + 1 >= end) break;

            // Find process `begin`
            std::size_t body = procPos + 1;
            int par = 0;
            while (body < procEnd) {
                if (tokens[body].text == "(") ++par;
                else if (tokens[body].text == ")" && par > 0) --par;
                else if (par == 0 && idx.isWord(body, "begin")) { ++body; break; }
                ++body;
            }

            // Detect clock edge inside process
            std::string clockKey;
            bool rising = true;
            std::optional<std::string> asyncReset;
            for (std::size_t k = body; k + 3 < procEnd; ++k) {
                if ((idx.isWord(k, "rising_edge") || idx.isWord(k, "falling_edge")) &&
                    tokens[k + 1].text == "(" && tokens[k + 2].kind == parser::HdlTokenKind::Identifier) {
                    clockKey = std::string(idx.tokenKey(k + 2));
                    rising = idx.isWord(k, "rising_edge");
                    unit.clockKeys.insert(clockKey);
                    break;
                }
                if (tokens[k].kind == parser::HdlTokenKind::Identifier &&
                    tokens[k + 1].text == "'" && idx.isWord(k + 2, "event")) {
                    clockKey = std::string(idx.tokenKey(k));
                    rising = true;
                    unit.clockKeys.insert(clockKey);
                    break;
                }
            }

            // Check async reset in first `if rst = '0' then ... elsif rising_edge(clk)`
            if (!clockKey.empty() && body < procEnd && idx.isWord(body, "if")) {
                std::size_t thenTok = body + 1;
                while (thenTok < procEnd && !idx.isWord(thenTok, "then")) ++thenTok;
                bool hasEdgeInFirstIf = false;
                for (std::size_t k = body + 1; k < thenTok; ++k) {
                    if (idx.isWord(k, "rising_edge") || idx.isWord(k, "falling_edge") || idx.isWord(k, "event")) {
                        hasEdgeInFirstIf = true;
                        break;
                    }
                }
                if (!hasEdgeInFirstIf) {
                    for (std::size_t k = body + 1; k < thenTok; ++k) {
                        if (tokens[k].kind == parser::HdlTokenKind::Identifier && !isVhdlKeyword(idx.tokenKey(k))) {
                            asyncReset = std::string(idx.tokenKey(k));
                            unit.resetKeys.insert(*asyncReset);
                            unit.asyncResetKeys.insert(*asyncReset);
                            break;
                        }
                    }
                }
            }

            // Walk process assignments (tracking whether inside async reset branch vs clocked branch)
            bool inAsyncResetBranch = asyncReset.has_value();
            int ifDepth = 0;
            std::unordered_map<std::string, SequentialRegisterIr> blockRegs;
            for (std::size_t k = body; k < procEnd; ++k) {
                const auto kw = idx.tokenKey(k);
                if (kw == "if" && (k == body || !idx.isWord(k - 1, "end"))) {
                    ++ifDepth;
                    unit.maxBranchDepth = std::max<std::size_t>(unit.maxBranchDepth, static_cast<std::size_t>(ifDepth));
                    // Also check unreachable numeric comparisons for GJB9765.4.2.e!
                    continue;
                }
                if (kw == "elsif" && ifDepth == 1) {
                    inAsyncResetBranch = false;
                    continue;
                }
                if (kw == "end" && k + 1 < procEnd && idx.isWord(k + 1, "if")) {
                    if (ifDepth > 0) --ifDepth;
                    ++k;
                    continue;
                }

                // VHDL case (FSM detection)
                if (kw == "case" && (k == body || !idx.isWord(k - 1, "end")) && k + 2 < procEnd) {
                    std::size_t isTok = k + 1;
                    while (isTok < procEnd && !idx.isWord(isTok, "is")) ++isTok;
                    if (isTok == k + 2 && tokens[k + 1].kind == parser::HdlTokenKind::Identifier) {
                        const auto stateKey = std::string(idx.tokenKey(k + 1));
                        const auto sigIt = unit.signals.find(stateKey);
                        if (sigIt != unit.signals.end() && sigIt->second.isEnum) {
                            FsmIr fsm;
                            fsm.stateSignal = sigIt->second.name;
                            fsm.unitName = unit.name;
                            fsm.stateDeclLocation = sigIt->second.location;
                            fsm.caseLocation = {unit.source->path(), tokens[k].line, tokens[k].column, tokens[k].offset};
                            fsm.isEnumType = true;
                            fsm.hasSafeAttribute = safeAttributedTargets.contains(stateKey) ||
                                                   safeAttributedTargets.contains(sigIt->second.typeName);
                            if (enumTypes.contains(sigIt->second.typeName)) {
                                fsm.declaredStates = enumTypes[sigIt->second.typeName];
                                std::int64_t ord = 0;
                                for (const auto& st : fsm.declaredStates) {
                                    fsm.stateEncodings[st] = ord++;
                                }
                            }
                            // Extract transitions inside `case <state> is ... end case;`
                            std::size_t caseEnd = isTok + 1;
                            while (caseEnd + 1 < procEnd &&
                                   !(idx.isWord(caseEnd, "end") && idx.isWord(caseEnd + 1, "case"))) {
                                ++caseEnd;
                            }
                            std::vector<std::string> currentFromStates;
                            struct VhdlCondFrame {
                                std::string activeCond;
                                std::string firstCond;
                                std::size_t branchCount{1};
                            };
                            std::vector<VhdlCondFrame> vhdlConds;
                            bool inOthers = false;
                            for (std::size_t c = isTok + 1; c < caseEnd; ++c) {
                                if (idx.isWord(c, "when")) {
                                    currentFromStates.clear();
                                    vhdlConds.clear();
                                    inOthers = false;
                                    std::size_t arrow = c + 1;
                                    while (arrow < caseEnd && tokens[arrow].text != "=>") {
                                        if (idx.isWord(arrow, "others")) {
                                            inOthers = true;
                                            fsm.hasDefaultBranch = true;
                                        } else if (tokens[arrow].kind == parser::HdlTokenKind::Identifier) {
                                            const auto lbl = std::string(idx.tokenKey(arrow));
                                            if (fsm.declaredStates.contains(lbl)) {
                                                currentFromStates.push_back(lbl);
                                            }
                                        }
                                        ++arrow;
                                    }
                                    c = arrow;
                                    continue;
                                }
                                if (idx.isWord(c, "if") && (c == isTok + 1 || !idx.isWord(c - 1, "end"))) {
                                    std::size_t thenTok = c + 1;
                                    while (thenTok < caseEnd && !idx.isWord(thenTok, "then")) ++thenTok;
                                    const std::string cond = formatFsmConditionExpr(tokens, c + 1, thenTok);
                                    vhdlConds.push_back({cond, cond, 1});
                                    c = thenTok;
                                    continue;
                                }
                                if (idx.isWord(c, "elsif") && !vhdlConds.empty()) {
                                    std::size_t thenTok = c + 1;
                                    while (thenTok < caseEnd && !idx.isWord(thenTok, "then")) ++thenTok;
                                    const std::string cond = formatFsmConditionExpr(tokens, c + 1, thenTok);
                                    vhdlConds.back().activeCond = cond;
                                    ++vhdlConds.back().branchCount;
                                    c = thenTok;
                                    continue;
                                }
                                if (idx.isWord(c, "else") && !vhdlConds.empty()) {
                                    vhdlConds.back().activeCond = (vhdlConds.back().branchCount == 1)
                                        ? negateFsmCondition(vhdlConds.back().firstCond, true)
                                        : std::string("else");
                                    continue;
                                }
                                if (idx.isWord(c, "end") && c + 1 < caseEnd && idx.isWord(c + 1, "if")) {
                                    if (!vhdlConds.empty()) vhdlConds.pop_back();
                                    ++c;
                                    continue;
                                }
                                if (tokens[c].kind == parser::HdlTokenKind::Identifier &&
                                    c + 2 < caseEnd && tokens[c + 1].text == "<=") {
                                    const auto lhsKey = std::string(idx.tokenKey(c));
                                    const bool isStateTarget = (lhsKey == stateKey) ||
                                        lhsKey.find("next") != std::string::npos ||
                                        lhsKey.find("nxt") != std::string::npos ||
                                        lhsKey.find("state") != std::string::npos;
                                    if (isStateTarget) {
                                        std::vector<std::string> condList;
                                        for (const auto& f : vhdlConds) condList.push_back(f.activeCond);
                                        const std::string condText = joinFsmConditions(condList, true);
                                        std::size_t semi = c + 2;
                                        while (semi < caseEnd && tokens[semi].text != ";") ++semi;
                                        for (std::size_t r = c + 2; r < semi; ++r) {
                                            if (tokens[r].kind == parser::HdlTokenKind::Identifier) {
                                                const auto dst = std::string(idx.tokenKey(r));
                                                if (fsm.declaredStates.contains(dst)) {
                                                    if (inOthers) {
                                                        fsm.defaultResetsToSafeState = true;
                                                    } else {
                                                        for (const auto& from : currentFromStates) {
                                                            fsm.transitions.push_back({from, dst, condText,
                                                                {unit.source->path(), tokens[r].line, tokens[r].column, tokens[r].offset}});
                                                        }
                                                    }
                                                }
                                            }
                                        }
                                        c = semi;
                                    }
                                }
                            }
                            unit.fsms.push_back(std::move(fsm));
                        }
                    }
                }

                // Signal assignment: target <= rhs;
                if (tokens[k].kind == parser::HdlTokenKind::Identifier && !isVhdlKeyword(kw) &&
                    k + 1 < procEnd && tokens[k + 1].text == "<=") {
                    const std::string tKey = std::string(kw);
                    std::size_t semi = k + 2;
                    while (semi < procEnd && tokens[semi].text != ";") ++semi;

                    AssignmentIr asg;
                    asg.targetKey = tKey;
                    asg.targetName = tokens[k].text;
                    asg.lhsBegin = k;
                    asg.lhsEnd = k + 1;
                    asg.rhsBegin = k + 2;
                    asg.rhsEnd = semi;
                    asg.isNonBlocking = !clockKey.empty();
                    asg.insideAlways = true;
                    asg.insideResetBranch = inAsyncResetBranch;
                    asg.location = {unit.source->path(), tokens[k].line, tokens[k].column, tokens[k].offset};
                    for (std::size_t r = k + 2; r < semi; ++r) {
                        if (isCombOperator(tokens[r].text, true)) asg.rhsIsCombExpr = true;
                        if (tokens[r].kind == parser::HdlTokenKind::Identifier &&
                            !isVhdlKeyword(idx.tokenKey(r)) && !unit.constants.contains(std::string(idx.tokenKey(r)))) {
                            asg.rhsKeys.push_back(std::string(idx.tokenKey(r)));
                        }
                    }

                    if (!clockKey.empty() && !inAsyncResetBranch) {
                        unit.registerClockDomain[tKey] = {clockKey, rising};
                        auto& reg = blockRegs[tKey];
                        if (reg.regKey.empty()) {
                            reg.regKey = tKey;
                            reg.regName = tokens[k].text;
                            reg.clockKey = clockKey;
                            reg.clockName = clockKey;
                            reg.risingEdge = rising;
                            reg.resetKey = asyncReset;
                            reg.asyncReset = asyncReset.has_value();
                            reg.location = asg.location;
                        }
                        if (asg.rhsIsCombExpr) reg.rhsHasCombLogic = true;
                        for (const auto& rk : asg.rhsKeys) reg.dataSourceKeys.push_back(rk);
                        if (!asg.rhsIsCombExpr && asg.rhsKeys.size() == 1 && asg.rhsKeys[0] != tKey &&
                            reg.directSourceKey.empty()) {
                            reg.directFromSingleSignal = true;
                            reg.directSourceKey = asg.rhsKeys[0];
                        } else if (asg.rhsKeys.size() > 1 || asg.rhsIsCombExpr) {
                            reg.directFromSingleSignal = false;
                        }
                    }
                    unit.proceduralAssignments.push_back(std::move(asg));
                    k = semi;
                }
            }
            for (auto& [k, reg] : blockRegs) unit.registers.push_back(std::move(reg));
            i = procEnd + 2;
            while (i < end && tokens[i].text != ";") ++i;
            if (i < end) ++i;
            continue;
        }

        // Concurrent statement ending with `;`
        std::size_t stmtEnd = i;
        int par = 0;
        while (stmtEnd < end) {
            if (tokens[stmtEnd].text == "(") ++par;
            else if (tokens[stmtEnd].text == ")" && par > 0) --par;
            else if (tokens[stmtEnd].text == ";" && par == 0) break;
            ++stmtEnd;
        }
        if (stmtEnd >= end) break;

        // Check for port map instantiation (detect BUFG/CLKINT!)
        std::size_t portMapPos = stmtEnd;
        for (std::size_t k = i; k + 1 < stmtEnd; ++k) {
            if (idx.isWord(k, "port") && idx.isWord(k + 1, "map")) { portMapPos = k; break; }
        }
        if (portMapPos < stmtEnd) {
            // Pattern: label : [entity work.]target [generic map(...)] port map(...)
            std::string instName;
            std::string target;
            if (i + 2 < portMapPos && tokens[i + 1].text == ":") {
                instName = tokens[i].text;
                std::size_t t = i + 2;
                if (idx.isWord(t, "entity") || idx.isWord(t, "component")) ++t;
                while (t + 2 < portMapPos && tokens[t + 1].text == ".") t += 2;
                if (t < portMapPos) target = tokens[t].text;
            }
            if (!target.empty()) {
                InstanceIr inst;
                inst.name = instName;
                inst.target = target;
                inst.targetKey = asciiLower(target);
                inst.isClockBufferPrimitive = isClockBufferTarget(target);
                inst.isClockGenPrimitive = isClockGenTarget(target);
                inst.location = {unit.source->path(), tokens[i].line, tokens[i].column, tokens[i].offset};
                if (portMapPos + 2 < stmtEnd && tokens[portMapPos + 2].text == "(") {
                    const std::size_t pmClose = (idx.closeDelim[portMapPos + 2] < stmtEnd)
                        ? idx.closeDelim[portMapPos + 2] : skipBalanced(tokens, portMapPos + 2, stmtEnd) - 1;
                    for (std::size_t k = portMapPos + 3; k + 2 < pmClose; ++k) {
                        if (tokens[k + 1].text == "=>") {
                            const auto fKey = std::string(idx.tokenKey(k));
                            const auto aKey = std::string(idx.tokenKey(k + 2));
                            inst.portBindings.emplace_back(fKey, aKey);
                            if (inst.isClockBufferPrimitive &&
                                (fKey == "o" || fKey == "y" || fKey == "outclk" || fKey == "gl")) {
                                unit.bufferedClockNets.insert(aKey);
                            }
                            k += 2;
                        }
                    }
                }
                unit.instances.push_back(std::move(inst));
            }
            i = stmtEnd + 1;
            continue;
        }

        // Concurrent signal assignment: [label :] target <= expr [when cond [else expr2]];
        std::size_t lhsIdx = i;
        if (i + 2 < stmtEnd && tokens[i + 1].text == ":") lhsIdx = i + 2;
        std::size_t assignTok = stmtEnd;
        par = 0;
        for (std::size_t k = lhsIdx; k < stmtEnd; ++k) {
            if (tokens[k].text == "(") ++par;
            else if (tokens[k].text == ")" && par > 0) --par;
            else if (tokens[k].text == "<=" && par == 0) { assignTok = k; break; }
        }
        if (assignTok < stmtEnd && lhsIdx < assignTok && tokens[lhsIdx].kind == parser::HdlTokenKind::Identifier) {
            AssignmentIr asg;
            asg.targetName = tokens[lhsIdx].text;
            asg.targetKey = std::string(idx.tokenKey(lhsIdx));
            asg.lhsBegin = lhsIdx;
            asg.lhsEnd = assignTok;
            asg.rhsBegin = assignTok + 1;
            asg.rhsEnd = stmtEnd;
            asg.isContinuous = true;
            asg.location = {unit.source->path(), tokens[lhsIdx].line, tokens[lhsIdx].column, tokens[lhsIdx].offset};

            std::optional<std::size_t> lastWhen;
            std::optional<std::size_t> lastElse;
            par = 0;
            for (std::size_t k = assignTok + 1; k < stmtEnd; ++k) {
                if (tokens[k].text == "(") ++par;
                else if (tokens[k].text == ")" && par > 0) --par;
                if (par == 0) {
                    if (idx.isWord(k, "when")) { lastWhen = k; asg.isConditional = true; }
                    else if (idx.isWord(k, "else")) { lastElse = k; }
                }
                if (isCombOperator(tokens[k].text, true)) asg.rhsIsCombExpr = true;
                if (tokens[k].kind == parser::HdlTokenKind::Identifier &&
                    !isVhdlKeyword(idx.tokenKey(k)) && !unit.constants.contains(std::string(idx.tokenKey(k)))) {
                    asg.rhsKeys.push_back(std::string(idx.tokenKey(k)));
                }
            }
            if (lastWhen) {
                if (!lastElse || *lastElse < *lastWhen) {
                    asg.missingElse = true;
                } else if (*lastElse + 2 == stmtEnd &&
                           tokens[*lastElse + 1].kind == parser::HdlTokenKind::Identifier &&
                           idx.tokenKey(*lastElse + 1) == asg.targetKey) {
                    asg.selfHoldElse = true;
                }
            }
            unit.continuousAssignments.push_back(std::move(asg));
        }

        i = stmtEnd + 1;
    }

    computeCombinationalReachability(unit);
    detectVerifiedResetBridges(unit);
    // Resolve initial states for VHDL FSMs from reset-branch assignments
    for (auto& fsm : unit.fsms) {
        const auto sKey = asciiLower(fsm.stateSignal);
        for (const auto& asg : unit.proceduralAssignments) {
            if (!asg.insideResetBranch || asg.targetKey != sKey) continue;
            for (std::size_t r = asg.rhsBegin; r < asg.rhsEnd && r < tokens.size(); ++r) {
                if (tokens[r].kind == parser::HdlTokenKind::Identifier) {
                    const auto lit = std::string(idx.tokenKey(r));
                    if (fsm.declaredStates.contains(lit)) fsm.initialStates.insert(lit);
                }
            }
        }
    }
}

} // namespace

// ============================================================================
// TokenIndex
// ============================================================================

TokenIndex TokenIndex::build(const std::vector<parser::HdlToken>& tokens, bool vhdl) {
    TokenIndex idx;
    idx.tokens = &tokens;
    idx.caseInsensitive = vhdl;
    const std::size_t n = tokens.size();
    idx.closeDelim.assign(n, n);
    if (vhdl) {
        idx.lowered.resize(n);
        for (std::size_t i = 0; i < n; ++i) idx.lowered[i] = asciiLower(tokens[i].text);
    }

    // Match (), [], {} in single O(N) stack pass.
    std::vector<std::size_t> parenStack, bracketStack, braceStack;
    for (std::size_t i = 0; i < n; ++i) {
        const auto& t = tokens[i].text;
        if (t == "(") parenStack.push_back(i);
        else if (t == ")" && !parenStack.empty()) { idx.closeDelim[parenStack.back()] = i; parenStack.pop_back(); }
        else if (t == "[") bracketStack.push_back(i);
        else if (t == "]" && !bracketStack.empty()) { idx.closeDelim[bracketStack.back()] = i; bracketStack.pop_back(); }
        else if (t == "{") braceStack.push_back(i);
        else if (t == "}" && !braceStack.empty()) { idx.closeDelim[braceStack.back()] = i; braceStack.pop_back(); }
    }

    // Pre-index VHDL processes in a single O(N) pass!
    if (vhdl) {
        int genBlockDepth = 0;
        for (std::size_t i = 0; i < n; ++i) {
            const auto& w = idx.lowered[i];
            if (w == "end" && i + 1 < n) {
                const auto& next = idx.lowered[i + 1];
                if ((next == "generate" || next == "block") && genBlockDepth > 0) --genBlockDepth;
                continue;
            }
            if (w == "generate" || w == "block") { ++genBlockDepth; continue; }
            if (w == "process" && (i == 0 || idx.lowered[i - 1] != "end")) {
                std::size_t j = i + 1;
                while (j + 1 < n && !(idx.lowered[j] == "end" && idx.lowered[j + 1] == "process")) ++j;
                if (j + 1 < n) {
                    const std::size_t endTok = j + 2;
                    idx.processes.push_back({
                        i, endTok,
                        tokens[i].line, tokens[j + 1].line,
                        tokens[i].offset, tokens[j + 1].offset + tokens[j + 1].text.size(),
                        genBlockDepth > 0
                    });
                    i = endTok - 1;
                }
            }
        }
    }
    return idx;
}

std::optional<std::size_t> TokenIndex::findTokenAt(std::size_t line, std::size_t column) const noexcept {
    if (!tokens || tokens->empty()) return std::nullopt;
    const auto it = std::lower_bound(tokens->begin(), tokens->end(), std::pair{line, column},
        [](const parser::HdlToken& tok, const std::pair<std::size_t, std::size_t>& key) {
            return std::pair{tok.line, tok.column} < key;
        });
    if (it != tokens->end() && it->line == line && it->column == column) {
        return static_cast<std::size_t>(it - tokens->begin());
    }
    return std::nullopt;
}

std::optional<std::size_t> TokenIndex::findProcessContainingLine(std::size_t line) const noexcept {
    auto it = std::upper_bound(processes.begin(), processes.end(), line,
        [](std::size_t l, const IndexedProcessSpan& sp) { return l < sp.startLine; });
    if (it == processes.begin()) return std::nullopt;
    --it;
    if (line >= it->startLine && line <= it->endLine) {
        return static_cast<std::size_t>(it - processes.begin());
    }
    return std::nullopt;
}

std::string_view TokenIndex::tokenKey(std::size_t index) const noexcept {
    if (caseInsensitive) return lowered[index];
    return (*tokens)[index].text;
}

bool TokenIndex::isWord(std::size_t index, std::string_view word) const noexcept {
    if (!tokens || index >= tokens->size()) return false;
    return caseInsensitive ? (lowered[index] == word) : ((*tokens)[index].text == word);
}

// ============================================================================
// Constant & Expression Analyzers
// ============================================================================

std::optional<std::int64_t> evaluateConstExpr(
    const std::vector<parser::HdlToken>& tokens,
    std::size_t begin, std::size_t end,
    const std::map<std::string, std::int64_t>& constants,
    bool vhdl) {
    if (begin >= end || end > tokens.size()) return std::nullopt;
    ConstExprParser parser(tokens, begin, end, constants, vhdl);
    return parser.parse();
}

ExprSummary analyzeExpr(const UnitIr& unit, std::size_t begin, std::size_t end) {
    ExprSummary out;
    if (!unit.tokens || begin >= end || end > unit.tokens->size()) return out;
    const auto& tokens = *unit.tokens;
    const bool vhdl = (unit.language == core::HdlLanguage::Vhdl);

    // Strip outer balanced parentheses
    while (end > begin + 1 && tokens[begin].text == "(" && tokens[end - 1].text == ")") {
        int depth = 0;
        bool fullWrap = true;
        for (std::size_t k = begin; k < end; ++k) {
            if (tokens[k].text == "(") ++depth;
            else if (tokens[k].text == ")") --depth;
            if (depth == 0 && k + 1 < end) { fullWrap = false; break; }
        }
        if (!fullWrap) break;
        ++begin;
        --end;
    }

    // Try constant folding first
    out.constantValue = evaluateConstExpr(tokens, begin, end, unit.constants, vhdl);

    // Single identifier or bit/slice select
    if (!vhdl && tokens[begin].kind == parser::HdlTokenKind::Identifier && !isVerilogKeyword(tokens[begin].text)) {
        const auto sigIt = unit.signals.find(tokens[begin].text);
        if (begin + 1 == end && sigIt != unit.signals.end()) {
            out.width = sigIt->second.width;
            out.isSigned = sigIt->second.isSigned;
            out.referencedKeys.push_back(sigIt->second.key);
            return out;
        }
        // Single or multi-dimension bit-select / slice / unpacked array indexing:
        //   packed:   vec[i] -> 1 bit, vec[msb:lsb] -> |msb-lsb|+1, vec[base +: W] -> W
        //   unpacked: arr[i] -> element width (sig.width),
        //             arr[i][bit] -> 1 bit, arr[i][msb:lsb] -> |msb-lsb|+1, arr[i][base +: W] -> W
        if (begin + 3 < end && tokens[begin + 1].text == "[" && tokens[end - 1].text == "]") {
            std::vector<std::pair<std::size_t, std::size_t>> dims;
            std::size_t cur = begin + 1;
            bool validChain = true;
            while (cur < end) {
                if (tokens[cur].text != "[") { validChain = false; break; }
                const std::size_t closeB = skipBalanced(tokens, cur, end);
                if (closeB <= cur + 2 || closeB > end) { validChain = false; break; }
                dims.emplace_back(cur, closeB); // [cur, closeB) where tokens[closeB-1] == "]"
                cur = closeB;
            }
            if (validChain && cur == end && !dims.empty()) {
                out.hasBitSelectOrSlice = true;
                if (sigIt != unit.signals.end()) out.referencedKeys.push_back(sigIt->second.key);
                const bool isUnpackedArr = (sigIt != unit.signals.end() && sigIt->second.isArray);
                auto analyzePackedBracket = [&](std::size_t bOpen, std::size_t bCloseEnd) -> std::optional<std::size_t> {
                    std::size_t colon = bCloseEnd;
                    bool indexedPart = false;
                    int p = 0;
                    for (std::size_t k = bOpen + 1; k + 1 < bCloseEnd; ++k) {
                        if (tokens[k].text == "(") ++p;
                        else if (tokens[k].text == ")" && p > 0) --p;
                        else if (p == 0 && (tokens[k].text == "+:" || tokens[k].text == "-:")) {
                            colon = k; indexedPart = true; break;
                        } else if (p == 0 && tokens[k].text == ":") {
                            colon = k; break;
                        }
                    }
                    if (colon == bCloseEnd) {
                        return std::size_t{1};
                    }
                    if (indexedPart) {
                        if (auto w = evaluateConstExpr(tokens, colon + 1, bCloseEnd - 1, unit.constants, false)) {
                            if (*w > 0) return static_cast<std::size_t>(*w);
                        }
                        return std::nullopt;
                    }
                    auto l = evaluateConstExpr(tokens, bOpen + 1, colon, unit.constants, false);
                    auto r = evaluateConstExpr(tokens, colon + 1, bCloseEnd - 1, unit.constants, false);
                    if (l && r) return static_cast<std::size_t>(std::abs(*l - *r) + 1);
                    return std::nullopt;
                };
                if (isUnpackedArr) {
                    if (dims.size() == 1) {
                        // Single index into unpacked array: check if it's a single element or a slice
                        bool hasColon = false;
                        int p = 0;
                        for (std::size_t k = dims[0].first + 1; k + 1 < dims[0].second; ++k) {
                            if (tokens[k].text == "(") ++p;
                            else if (tokens[k].text == ")" && p > 0) --p;
                            else if (p == 0 && (tokens[k].text == ":" || tokens[k].text == "+:" || tokens[k].text == "-:")) {
                                hasColon = true; break;
                            }
                        }
                        if (!hasColon) {
                            out.width = sigIt->second.width;
                            out.isSigned = sigIt->second.isSigned;
                        }
                    } else if (dims.size() == 2) {
                        // Unpacked element followed by packed bit-select/part-select: arr[i][bit] / arr[i][hi:lo]
                        out.width = analyzePackedBracket(dims[1].first, dims[1].second);
                    }
                } else if (dims.size() == 1) {
                    out.width = analyzePackedBracket(dims[0].first, dims[0].second);
                }
                return out;
            }
        }
    }

    // Single numeric literal
    if (!vhdl && begin + 1 == end && tokens[begin].kind == parser::HdlTokenKind::Number) {
        bool hasXZ = false, hasZ = false;
        auto parsed = parseVerilogNumericLiteral(tokens[begin].text, &hasXZ, &hasZ);
        out.containsXZ = hasXZ;
        out.containsZ = hasZ;
        if (parsed && parsed->second) out.width = parsed->second;
        return out;
    }

    // Concatenation `{a, b, ...}` or replication `{N{a}}`
    if (!vhdl && tokens[begin].text == "{" && tokens[end - 1].text == "}" &&
        skipBalanced(tokens, begin, end) == end) {
        // Check replication `{N{inner}}`
        std::size_t innerBrace = begin + 1;
        while (innerBrace < end - 1 && tokens[innerBrace].text != "{" && tokens[innerBrace].text != ",") ++innerBrace;
        if (innerBrace < end - 1 && tokens[innerBrace].text == "{" && tokens[end - 2].text == "}") {
            auto repCount = evaluateConstExpr(tokens, begin + 1, innerBrace, unit.constants, false);
            auto inner = analyzeExpr(unit, innerBrace, end - 1);
            if (repCount && *repCount > 0 && inner.width) {
                out.width = static_cast<std::size_t>(*repCount) * (*inner.width);
            }
            out.referencedKeys = std::move(inner.referencedKeys);
            return out;
        }
        // Standard concatenation `{e1, e2, ...}`
        std::size_t totalW = 0;
        bool allKnown = true;
        std::size_t elemStart = begin + 1;
        int p = 0, b = 0, br = 0;
        for (std::size_t k = begin + 1; k <= end - 1; ++k) {
            const bool isSep = (k == end - 1) ||
                (p == 0 && b == 0 && br == 0 && tokens[k].text == ",");
            if (!isSep) {
                if (tokens[k].text == "(") ++p;
                else if (tokens[k].text == ")" && p > 0) --p;
                else if (tokens[k].text == "[") ++b;
                else if (tokens[k].text == "]" && b > 0) --b;
                else if (tokens[k].text == "{") ++br;
                else if (tokens[k].text == "}" && br > 0) --br;
                continue;
            }
            auto sub = analyzeExpr(unit, elemStart, k);
            if (sub.width) totalW += *sub.width;
            else allKnown = false;
            for (auto& rk : sub.referencedKeys) out.referencedKeys.push_back(std::move(rk));
            elemStart = k + 1;
        }
        if (allKnown && totalW > 0) out.width = totalW;
        return out;
    }

    // General expression scan (collects referenced keys, comb ops, max operand width)
    std::optional<std::size_t> maxW;
    for (std::size_t k = begin; k < end; ++k) {
        const auto& t = tokens[k];
        if (isCombOperator(t.text, vhdl)) out.isCombinationalExpr = true;
        if (t.text == "+" || t.text == "-" || t.text == "*" || t.text == "/") out.hasArithmeticOp = true;
        if (exprTokenHasZ(t, vhdl)) { out.containsZ = true; out.containsXZ = true; }
        if (t.kind == parser::HdlTokenKind::Identifier) {
            const auto key = vhdl ? asciiLower(t.text) : t.text;
            if ((vhdl ? isVhdlKeyword(key) : isVerilogKeyword(key)) || unit.constants.contains(key)) continue;
            out.referencedKeys.push_back(key);
            if (auto it = unit.signals.find(key); it != unit.signals.end()) {
                if (it->second.isSigned) out.hasSignedTerm = true;
                else out.hasUnsignedTerm = true;
                if (it->second.width) maxW = maxW ? std::max(*maxW, *it->second.width) : it->second.width;
            }
        }
    }
    if (out.hasArithmeticOp && out.hasSignedTerm && out.hasUnsignedTerm) {
        out.hasMixedSignedArithmetic = true;
    }
    return out;
}

// ============================================================================
// DesignIr Builder
// ============================================================================

DesignIr buildDesignIr(
    std::span<const core::SourceFile> sources,
    const std::vector<std::shared_ptr<const std::vector<parser::HdlToken>>>& tokenViews) {
    DesignIr design;

    for (std::size_t s = 0; s < sources.size(); ++s) {
        if (sources[s].language() != core::HdlLanguage::Vhdl || s >= tokenViews.size() || !tokenViews[s]) continue;
        const auto& tokens = *tokenViews[s];
        const auto idx = TokenIndex::build(tokens, true);
        for (std::size_t i = 0; i + 2 < tokens.size(); ++i) {
            if (idx.isWord(i, "package") && !idx.isWord(i + 1, "body") &&
                (i == 0 || !idx.isWord(i - 1, "end"))) {
                std::size_t pkgEnd = i + 2;
                while (pkgEnd + 1 < tokens.size() &&
                       !(idx.isWord(pkgEnd, "end") && (idx.isWord(pkgEnd + 1, "package") ||
                                                       tokens[pkgEnd + 1].text == ";"))) {
                    ++pkgEnd;
                }
                for (std::size_t k = i + 2; k < pkgEnd; ++k) {
                    if (idx.isWord(k, "constant") && k + 3 < pkgEnd &&
                        tokens[k + 1].kind == parser::HdlTokenKind::Identifier) {
                        const auto cname = std::string(idx.tokenKey(k + 1));
                        std::size_t semi = k + 2, assignTok = pkgEnd;
                        while (semi < pkgEnd && tokens[semi].text != ";") {
                            if (tokens[semi].text == ":=" && assignTok == pkgEnd) assignTok = semi;
                            ++semi;
                        }
                        if (assignTok < semi) {
                            if (auto val = evaluateConstExpr(tokens, assignTok + 1, semi, design.packageConstants, true)) {
                                design.packageConstants[cname] = *val;
                            }
                        }
                        k = semi;
                    } else if (idx.isWord(k, "type") && k + 3 < pkgEnd &&
                               idx.isWord(k + 2, "is") && tokens[k + 3].text == "(") {
                        const auto tName = std::string(idx.tokenKey(k + 1));
                        const std::size_t closeP = (idx.closeDelim[k + 3] < pkgEnd)
                            ? idx.closeDelim[k + 3] : skipBalanced(tokens, k + 3, pkgEnd) - 1;
                        std::set<std::string> lits;
                        std::int64_t ord = 0;
                        for (std::size_t m = k + 4; m < closeP; ++m) {
                            if (tokens[m].kind == parser::HdlTokenKind::Identifier) {
                                const auto lk = std::string(idx.tokenKey(m));
                                lits.insert(lk);
                                design.packageConstants[lk] = ord++;
                            }
                        }
                        if (!lits.empty()) design.packageEnumTypes[tName] = std::move(lits);
                        k = closeP;
                    }
                }
                i = pkgEnd;
            }
        }
    }

    for (std::size_t s = 0; s < sources.size(); ++s) {
        if (s >= tokenViews.size() || !tokenViews[s]) continue;
        const auto& src = sources[s];
        const auto& tokens = *tokenViews[s];
        if (src.language() == core::HdlLanguage::Verilog || src.language() == core::HdlLanguage::SystemVerilog) {
            const auto idx = TokenIndex::build(tokens, false);
            for (std::size_t i = 0; i + 1 < tokens.size(); ++i) {
                if (tokens[i].text == "module" && tokens[i + 1].kind == parser::HdlTokenKind::Identifier) {
                    std::size_t modEnd = i + 2;
                    while (modEnd < tokens.size() && tokens[modEnd].text != "endmodule") ++modEnd;
                    if (modEnd >= tokens.size()) break;
                    UnitIr unit;
                    unit.name = tokens[i + 1].text;
                    unit.key = unit.name;
                    unit.language = src.language();
                    unit.source = &src;
                    unit.tokens = &tokens;
                    unit.beginToken = i;
                    unit.endToken = modEnd;
                    unit.location = {src.path(), tokens[i + 1].line, tokens[i + 1].column, tokens[i + 1].offset};
                    parseVerilogUnit(unit, idx);
                    for (const auto& inst : unit.instances) design.allInstantiatedUnitKeys.insert(inst.targetKey);
                    design.unitByKey[unit.key] = design.units.size();
                    design.units.push_back(std::move(unit));
                    i = modEnd;
                }
            }
        } else if (src.language() == core::HdlLanguage::Vhdl) {
            const auto idx = TokenIndex::build(tokens, true);
            // Locate entity spans and matching architecture spans in this file
            for (std::size_t i = 0; i + 2 < tokens.size(); ++i) {
                if (idx.isWord(i, "entity") && idx.isWord(i + 2, "is") &&
                    (i == 0 || !idx.isWord(i - 1, "end"))) {
                    const std::string entName = tokens[i + 1].text;
                    const std::string entKey = std::string(idx.tokenKey(i + 1));
                    // Find extent covering entity + matching architecture in the same file
                    std::size_t unitEnd = tokens.size();
                    for (std::size_t k = i + 3; k + 2 < tokens.size(); ++k) {
                        if (idx.isWord(k, "entity") && idx.isWord(k + 2, "is") &&
                            !idx.isWord(k - 1, "end")) {
                            unitEnd = k;
                            break;
                        }
                    }
                    UnitIr unit;
                    unit.name = entName;
                    unit.key = entKey;
                    unit.language = core::HdlLanguage::Vhdl;
                    unit.source = &src;
                    unit.tokens = &tokens;
                    unit.beginToken = i;
                    unit.endToken = unitEnd;
                    unit.location = {src.path(), tokens[i + 1].line, tokens[i + 1].column, tokens[i + 1].offset};
                    parseVhdlUnit(unit, idx, design.packageConstants, design.packageEnumTypes);
                    for (const auto& inst : unit.instances) design.allInstantiatedUnitKeys.insert(inst.targetKey);
                    design.unitByKey[unit.key] = design.units.size();
                    design.units.push_back(std::move(unit));
                    i = (unitEnd > i) ? unitEnd - 1 : i;
                }
            }
        }
    }

    return design;
}

namespace {

bool isGrayCodedSignalName(std::string_view key) noexcept {
    return asciiContainsInsensitive(key, "gray") ||
           asciiContainsInsensitive(key, "gry") ||
           asciiContainsInsensitive(key, "gptr");
}

bool isGrayEncodedSource(const UnitIr& unit, const std::string& sigKey) {
    if (isGrayCodedSignalName(sigKey)) return true;
    if (!unit.tokens) return false;
    const auto& tokens = *unit.tokens;
    const auto checkSpan = [&](std::size_t b, std::size_t e) {
        bool hasXor = false;
        bool hasRightShift = false;
        for (std::size_t i = b; i < e && i < tokens.size(); ++i) {
            if (tokens[i].text == "^" || asciiEqualInsensitive(tokens[i].text, "xor")) hasXor = true;
            if (tokens[i].text == ">>" || asciiEqualInsensitive(tokens[i].text, "srl") ||
                asciiEqualInsensitive(tokens[i].text, "shift_right")) hasRightShift = true;
        }
        return hasXor && hasRightShift;
    };
    for (const auto& asg : unit.proceduralAssignments) {
        if (asg.targetKey == sigKey && checkSpan(asg.rhsBegin, asg.rhsEnd)) return true;
    }
    for (const auto& asg : unit.continuousAssignments) {
        if (asg.targetKey == sigKey && checkSpan(asg.rhsBegin, asg.rhsEnd)) return true;
    }
    return false;
}

bool areClocksExemptByConstraints(const project::ConstraintModel* constraints,
                                  std::string_view srcClk, std::string_view dstClk,
                                  std::string& exemptStatusOut) {
    if (!constraints || constraints->empty()) return false;
    if (constraints->areClocksSynchronous(srcClk, dstClk)) {
        exemptStatusOut = "synchronous-constraint";
        return true;
    }
    if (constraints->isExplicitFalsePath(srcClk, dstClk)) {
        exemptStatusOut = "false-path";
        return true;
    }
    return false;
}

int irCdcStatusRank(std::string_view status) noexcept {
    if (status == "comb-in-cdc") return 6;
    if (status == "stage1-feedback") return 5;
    if (status == "multi-bit-skew-risk") return 4;
    if (status == "unsynchronized") return 3;
    if (status == "gray-synchronized") return 2;
    if (status == "synchronized") return 1;
    return 0;
}

void addUniqueCdcSummary(AnalysisResult& result, CdcCrossingSummary summary) {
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
            if (irCdcStatusRank(summary.status) > irCdcStatusRank(existing.status)) {
                existing.status = std::move(summary.status);
            }
            return;
        }
    }
    result.cdcCrossings.push_back(std::move(summary));
}

// Cross-module hierarchical CDC analysis using DesignIr (handles assign-bridged child outputs,
// combinational glue logic, and parent-child port clock domain propagation).
void analyzeHierarchicalIrCdc(
    const DesignIr& design,
    const project::ConstraintModel* constraints,
    AnalysisResult& result) {
    auto isChildPortSynced = [](const UnitIr& child, const std::string& portKey,
                                const std::string& dstClkKey) -> bool {
        std::unordered_map<std::string, const SequentialRegisterIr*> regByKey;
        for (const auto& r : child.registers) regByKey[r.regKey] = &r;
        bool sawAnyReader = false;
        for (const auto& r : child.registers) {
            if (r.clockKey != dstClkKey) continue;
            bool readsPort = false;
            for (const auto& dk : r.dataSourceKeys) {
                if (dk == portKey) { readsPort = true; break; }
                if (auto cr = child.combReachability.find(dk);
                    cr != child.combReachability.end() && cr->second.sourceKeys.contains(portKey)) {
                    return false; // Combinational logic before stage-1 capture
                }
            }
            if (!readsPort) continue;
            sawAnyReader = true;
            if (r.rhsHasCombLogic || r.hasEnableFeedback) return false;
            // Shift-register 2-FF sync: `sync_r <= {sync_r[0], port_in};`
            if (r.isShiftRegisterSync) continue;
            // Classic 2-FF sync: `sync1 <= port_in; sync2 <= sync1;`
            if (!r.directFromSingleSignal || r.directSourceKey != portKey) return false;
            const bool hasStage2 = std::ranges::any_of(child.registers, [&](const SequentialRegisterIr& r2) {
                return r2.clockKey == dstClkKey && !r2.rhsHasCombLogic &&
                       r2.directFromSingleSignal && r2.directSourceKey == r.regKey;
            });
            if (!hasStage2) return false;
        }
        return sawAnyReader;
    };

    struct HierEndpoint {
        std::string clockName;
        bool hasComb{false};
        bool synced{false};
        bool isGray{false};
        bool isMultiBit{false};
        bool fromChild{false};
        core::SourceLocation location;
    };

    for (const auto& parent : design.units) {
        if (parent.instances.empty()) continue;
        std::unordered_set<std::string> parentTiming;
        for (const auto& c : parent.clockKeys) parentTiming.insert(c);
        for (const auto& r : parent.resetKeys) parentTiming.insert(r);

        std::unordered_map<std::string, std::vector<HierEndpoint>> writers;
        std::unordered_map<std::string, std::vector<HierEndpoint>> readers;

        // 1. Parent-local sequential writers & readers
        for (const auto& reg : parent.registers) {
            if (parentTiming.contains(reg.regKey)) continue;
            const auto sigIt = parent.signals.find(reg.regKey);
            const bool multiBit = (sigIt != parent.signals.end() && sigIt->second.width && *sigIt->second.width >= 2);
            writers[reg.regKey].push_back({reg.clockName, false, false,
                isGrayEncodedSource(parent, reg.regKey), multiBit, false, reg.location});
            for (const auto& dk : reg.dataSourceKeys) {
                if (dk == reg.regKey || parentTiming.contains(dk)) continue;
                readers[dk].push_back({reg.clockName, reg.rhsHasCombLogic, false, false, false, false, reg.location});
                if (auto cr = parent.combReachability.find(dk); cr != parent.combReachability.end()) {
                    for (const auto& orig : cr->second.sourceKeys) {
                        if (parentTiming.contains(orig)) continue;
                        readers[orig].push_back({reg.clockName,
                            reg.rhsHasCombLogic || cr->second.hasCombinationalOp,
                            false, false, false, false, reg.location});
                    }
                }
            }
        }

        // 2. Child instance ports mapped into parent wires & clock domains
        for (const auto& inst : parent.instances) {
            const auto targetIt = design.unitByKey.find(inst.targetKey);
            if (targetIt == design.unitByKey.end()) continue;
            const auto& child = design.units[targetIt->second];
            if (child.registers.empty()) continue;

            std::unordered_map<std::string, std::string> formalToActual;
            for (const auto& [formal, actual] : inst.portBindings) {
                if (!formal.empty() && !actual.empty()) formalToActual[formal] = actual;
            }
            auto mapChildClock = [&](const std::string& childClkKey, const std::string& childClkName) {
                if (auto it = formalToActual.find(childClkKey); it != formalToActual.end()) {
                    parentTiming.insert(it->second);
                    return it->second;
                }
                return child.name + "::" + childClkName;
            };

            // Child output/inout ports (including assign-bridged & comb-bridged outputs!)
            for (const auto& [pKey, pSig] : child.signals) {
                if (!pSig.isPort) continue;
                if (pSig.portDirection != parser::PortDirection::Output &&
                    pSig.portDirection != parser::PortDirection::Inout) continue;
                const auto actIt = formalToActual.find(pKey);
                if (actIt == formalToActual.end()) continue;
                const std::string& actualNet = actIt->second;
                if (parentTiming.contains(actualNet)) continue;
                const bool multiBit = (pSig.width && *pSig.width >= 2);

                if (auto domIt = child.registerClockDomain.find(pKey);
                    domIt != child.registerClockDomain.end()) {
                    const auto pClk = mapChildClock(domIt->second.first, domIt->second.first);
                    writers[actualNet].push_back({pClk, false, false,
                        isGrayEncodedSource(child, pKey), multiBit, true, inst.location});
                } else if (auto crIt = child.combReachability.find(pKey);
                           crIt != child.combReachability.end()) {
                    for (const auto& orig : crIt->second.sourceKeys) {
                        if (auto domIt = child.registerClockDomain.find(orig);
                            domIt != child.registerClockDomain.end()) {
                            const auto pClk = mapChildClock(domIt->second.first, domIt->second.first);
                            writers[actualNet].push_back({pClk, crIt->second.hasCombinationalOp, false,
                                isGrayEncodedSource(child, orig) || isGrayEncodedSource(child, pKey),
                                multiBit, true, inst.location});
                        }
                    }
                }
            }

            // Child input/inout ports read by child sequential registers (direct or comb-bridged)
            for (const auto& creg : child.registers) {
                const auto dstParentClk = mapChildClock(creg.clockKey, creg.clockName);
                auto recordInputRead = [&](const std::string& inPortKey, bool viaComb) {
                    const auto pIt = child.signals.find(inPortKey);
                    if (pIt == child.signals.end() || !pIt->second.isPort) return;
                    if (pIt->second.portDirection != parser::PortDirection::Input &&
                        pIt->second.portDirection != parser::PortDirection::Inout) return;
                    if (child.clockKeys.contains(inPortKey) || child.resetKeys.contains(inPortKey)) return;
                    const auto actIt = formalToActual.find(inPortKey);
                    if (actIt == formalToActual.end()) return;
                    const std::string& actualNet = actIt->second;
                    if (parentTiming.contains(actualNet)) return;
                    const bool synced = !viaComb && isChildPortSynced(child, inPortKey, creg.clockKey);
                    readers[actualNet].push_back({dstParentClk, viaComb, synced, false, false, true, inst.location});
                };
                for (const auto& dk : creg.dataSourceKeys) {
                    if (dk == creg.regKey) continue;
                    recordInputRead(dk, creg.rhsHasCombLogic);
                    if (auto cr = child.combReachability.find(dk); cr != child.combReachability.end()) {
                        for (const auto& orig : cr->second.sourceKeys) {
                            recordInputRead(orig, creg.rhsHasCombLogic || cr->second.hasCombinationalOp);
                        }
                    }
                }
            }
        }

        // Propagate parent continuous/comb nets from writers to readers (e.g. `assign w2 = w1;`)
        for (const auto& [netKey, cr] : parent.combReachability) {
            if (parentTiming.contains(netKey)) continue;
            if (!readers.contains(netKey)) continue;
            for (const auto& orig : cr.sourceKeys) {
                const auto wIt = writers.find(orig);
                if (wIt == writers.end()) continue;
                for (auto ep : wIt->second) {
                    ep.hasComb = ep.hasComb || cr.hasCombinationalOp;
                    writers[netKey].push_back(std::move(ep));
                }
            }
        }

        // 3. Emit cross-module CDC summaries
        for (const auto& [netKey, dstList] : readers) {
            if (parentTiming.contains(netKey)) continue;
            const auto srcIt = writers.find(netKey);
            if (srcIt == writers.end()) continue;
            const auto pSigIt = parent.signals.find(netKey);
            const std::string dispName = (pSigIt != parent.signals.end()) ? pSigIt->second.name : netKey;
            const bool parentMultiBit = (pSigIt != parent.signals.end() && pSigIt->second.width && *pSigIt->second.width >= 2);
            for (const auto& dst : dstList) {
                for (const auto& src : srcIt->second) {
                    if (!src.fromChild && !dst.fromChild) continue;
                    if (src.clockName == dst.clockName) continue;
                    std::string exemptStatus;
                    if (areClocksExemptByConstraints(constraints, src.clockName, dst.clockName, exemptStatus)) {
                        addUniqueCdcSummary(result, {parent.name, src.clockName, dst.clockName,
                            dispName, exemptStatus, dst.location});
                        continue;
                    }
                    std::string status;
                    const bool isGray = src.isGray || isGrayEncodedSource(parent, netKey);
                    const bool multiBitNonGray = !isGray && (src.isMultiBit || parentMultiBit);
                    if (src.hasComb || dst.hasComb) {
                        status = "comb-in-cdc";
                    } else if (dst.synced) {
                        status = isGray ? "gray-synchronized"
                            : (multiBitNonGray ? "multi-bit-skew-risk" : "synchronized");
                    } else {
                        status = "unsynchronized";
                    }
                    addUniqueCdcSummary(result, {parent.name, src.clockName, dst.clockName,
                        dispName, status, dst.location});
                }
            }
        }
    }

    // Refresh cdcRiskCount on already-recorded moduleMetrics entries.
    for (auto& m : result.moduleMetrics) {
        std::size_t risks = 0;
        for (const auto& c : result.cdcCrossings) {
            if (c.moduleName == m.moduleName &&
                c.status != "synchronized" && c.status != "gray-synchronized" &&
                c.status != "synchronous-constraint" && c.status != "false-path") {
                ++risks;
            }
        }
        m.cdcRiskCount = risks;
    }
}

void recordFsmDiagramSummary(const UnitIr& unit, const FsmIr& fsm, AnalysisResult& result) {
    for (const auto& existing : result.fsmDiagrams) {
        if (existing.moduleName == unit.name && existing.stateSignal == fsm.stateSignal) return;
    }
    FsmDiagramSummary summary;
    summary.moduleName = unit.name;
    summary.stateSignal = fsm.stateSignal;
    summary.hasSafeAttribute = fsm.hasSafeAttribute;
    summary.location = fsm.caseLocation.line > 0 ? fsm.caseLocation : fsm.stateDeclLocation;

    std::set<std::string> allStates = fsm.declaredStates;
    for (const auto& [st, enc] : fsm.stateEncodings) {
        static_cast<void>(enc);
        allStates.insert(st);
    }
    for (const auto& tr : fsm.transitions) {
        allStates.insert(tr.fromState);
        allStates.insert(tr.toState);
    }
    summary.states.assign(allStates.begin(), allStates.end());

    // Build adjacency list & deduplicated edges, merging distinct transition conditions cleanly.
    std::map<std::string, std::set<std::string>> adj;
    std::map<std::pair<std::string, std::string>, std::size_t> edgeIndexByPair;
    std::map<std::pair<std::string, std::string>, std::set<std::string>> seenCondsByPair;
    for (const auto& tr : fsm.transitions) {
        adj[tr.fromState].insert(tr.toState);
        const auto pairKey = std::make_pair(tr.fromState, tr.toState);
        auto [it, inserted] = edgeIndexByPair.emplace(pairKey, summary.transitions.size());
        if (inserted) {
            std::size_t dist = 0;
            const auto fIt = fsm.stateEncodings.find(tr.fromState);
            const auto tIt = fsm.stateEncodings.find(tr.toState);
            if (fIt != fsm.stateEncodings.end() && tIt != fsm.stateEncodings.end()) {
                dist = static_cast<std::size_t>(
                    std::popcount(static_cast<std::uint64_t>(fIt->second ^ tIt->second)));
            }
            if (!tr.condition.empty()) seenCondsByPair[pairKey].insert(tr.condition);
            summary.transitions.push_back({tr.fromState, tr.toState, dist, tr.condition});
        } else if (!tr.condition.empty() && seenCondsByPair[pairKey].insert(tr.condition).second) {
            auto& existingCond = summary.transitions[it->second].condition;
            if (existingCond.empty()) existingCond = tr.condition;
            else existingCond += " | " + tr.condition;
        }
    }

    // Initial states: prefer detected reset-branch states, else fallback to first declared state if present
    std::set<std::string> initials = fsm.initialStates;
    if (initials.empty() && !summary.states.empty()) {
        for (const auto& st : summary.states) {
            if (asciiContainsInsensitive(st, "idle") || asciiContainsInsensitive(st, "init") ||
                asciiContainsInsensitive(st, "reset")) {
                initials.insert(st);
            }
        }
        if (initials.empty()) initials.insert(summary.states.front());
    }
    summary.initialStates.assign(initials.begin(), initials.end());

    // BFS reachability from initial states
    std::set<std::string> visited;
    std::queue<std::string> q;
    for (const auto& init : initials) {
        if (visited.insert(init).second) q.push(init);
    }
    while (!q.empty()) {
        const auto cur = q.front();
        q.pop();
        if (const auto it = adj.find(cur); it != adj.end()) {
            for (const auto& nxt : it->second) {
                if (visited.insert(nxt).second) q.push(nxt);
            }
        }
    }
    for (const auto& st : summary.states) {
        if (!visited.contains(st)) summary.unreachableStates.push_back(st);
        const auto it = adj.find(st);
        const bool hasOutgoingToOther = (it != adj.end()) &&
            std::ranges::any_of(it->second, [&](const auto& dst) { return dst != st; });
        if (!summary.transitions.empty() && !hasOutgoingToOther) {
            summary.deadlockStates.push_back(st);
        }
    }
    result.fsmDiagrams.push_back(std::move(summary));
}

void recordModuleComplexity(const UnitIr& unit, AnalysisResult& result) {
    for (const auto& existing : result.moduleMetrics) {
        if (existing.moduleName == unit.name) return;
    }
    ModuleComplexitySummary m;
    m.moduleName = unit.name;
    m.registerCount = unit.registers.size();
    m.combAssignCount = unit.continuousAssignments.size();
    for (const auto& asg : unit.proceduralAssignments) {
        if (!asg.isNonBlocking) ++m.combAssignCount;
    }
    m.clockCount = unit.clockKeys.size();
    m.resetCount = unit.resetKeys.size();
    m.instanceCount = unit.instances.size();
    m.fsmCount = unit.fsms.size();
    m.maxBranchDepth = unit.maxBranchDepth;
    m.location = unit.location;
    for (const auto& c : result.cdcCrossings) {
        if (c.moduleName == unit.name &&
            c.status != "synchronized" && c.status != "gray-synchronized" &&
            c.status != "synchronous-constraint" && c.status != "false-path") {
            ++m.cdcRiskCount;
        }
    }
    result.moduleMetrics.push_back(std::move(m));
}

} // namespace

// ============================================================================
// Industrial Verilog GJB 10157-2021 Rule Evaluator
// ============================================================================

void evaluateIndustrialVerilogRules(
    const DesignIr& design,
    const AnalysisOptions& options,
    AnalysisResult& result,
    const project::ConstraintModel* constraints) {
    // Pre-build reverse targetKey -> deduplicated parameter override specializations
    // once in O(total_instances) instead of O(parameterized_units * total_instances).
    struct InstSpecialization {
        std::string parentName;
        std::string instName;
        std::map<std::string, std::int64_t> overrides;
    };
    std::unordered_map<std::string, std::vector<InstSpecialization>> specializationsByTarget;
    {
        std::unordered_map<std::string, std::set<std::map<std::string, std::int64_t>>> seenByTarget;
        for (const auto& other : design.units) {
            for (const auto& inst : other.instances) {
                if (inst.paramOverrides.empty()) continue;
                if (seenByTarget[inst.targetKey].insert(inst.paramOverrides).second) {
                    specializationsByTarget[inst.targetKey].push_back(
                        {other.name, inst.name, inst.paramOverrides});
                }
            }
        }
    }

    for (const auto& unit : design.units) {
        if (unit.language != core::HdlLanguage::Verilog &&
            unit.language != core::HdlLanguage::SystemVerilog) continue;
        if (!unit.source || !unit.tokens) continue;

        const bool isTop = options.topModule
            ? (unit.name == *options.topModule)
            : !design.allInstantiatedUnitKeys.contains(unit.key);

        // 1. GJB10157.5.2.10 (R-2-10): 禁止顶层的输入管脚悬空
        // Check actual usage of every top-level input port across the entire module body.
        if (isTop) {
            std::unordered_set<std::string> usedNames;
            const auto& tokens = *unit.tokens;
            // Collect all identifier uses outside declaration headers
            std::unordered_set<std::size_t> declOffsets;
            for (const auto& [k, sig] : unit.signals) declOffsets.insert(sig.location.byteOffset);
            for (const auto& asg : unit.continuousAssignments) {
                for (const auto& rk : asg.rhsKeys) usedNames.insert(rk);
            }
            for (const auto& asg : unit.proceduralAssignments) {
                for (const auto& rk : asg.rhsKeys) usedNames.insert(rk);
                for (const auto& ck : asg.tristateEnableKeys) usedNames.insert(ck);
            }
            for (const auto& reg : unit.registers) {
                usedNames.insert(reg.clockKey);
                if (reg.resetKey) usedNames.insert(*reg.resetKey);
                for (const auto& dk : reg.dataSourceKeys) usedNames.insert(dk);
                for (const auto& ck : reg.controlKeys) usedNames.insert(ck);
            }
            for (const auto& inst : unit.instances) {
                for (const auto& [f, a] : inst.portBindings) {
                    static_cast<void>(f);
                    usedNames.insert(a);
                }
            }
            // Also scan sensitivity lists, array index expressions, and function/task calls inside module body
            for (std::size_t i = unit.beginToken; i < unit.endToken; ++i) {
                if (tokens[i].kind != parser::HdlTokenKind::Identifier) continue;
                const auto& txt = tokens[i].text;
                if (!unit.signals.contains(txt)) continue;
                if (declOffsets.contains(tokens[i].offset)) continue;
                // Exclude bare non-ANSI port list entry before first ';'
                if (i > unit.beginToken && (tokens[i - 1].text == "input" || tokens[i - 1].text == "output" ||
                    tokens[i - 1].text == "inout" || tokens[i - 1].text == "wire" || tokens[i - 1].text == "reg" ||
                    tokens[i - 1].text == "logic")) continue;
                // Check if inside module header port list `module foo(a, b, c);`
                bool inHeader = false;
                for (std::size_t h = unit.beginToken; h < i; ++h) {
                    if (tokens[h].text == ";") { inHeader = false; break; }
                    if (tokens[h].text == "(") inHeader = true;
                }
                if (inHeader) continue;
                // Exclude non-ANSI port declaration line `input [3:0] adderb;`
                bool inDeclStmt = false;
                for (std::size_t b = i; b > unit.beginToken; --b) {
                    const auto& bt = tokens[b - 1].text;
                    if (bt == ";" || bt == "begin" || bt == "end") break;
                    if (bt == "input" || bt == "output" || bt == "inout" || bt == "wire" || bt == "reg" || bt == "logic") {
                        inDeclStmt = true;
                        break;
                    }
                }
                if (!inDeclStmt) usedNames.insert(txt);
            }

            for (const auto& [k, sig] : unit.signals) {
                if (!sig.isPort || sig.portDirection != parser::PortDirection::Input) continue;
                if (!usedNames.contains(k)) {
                    emitIrViolation(result, "GJB10157.5.2.10", sig.location,
                        "禁止顶层的输入管脚 " + sig.name + " 悬空（未被模块内部任何逻辑或子模块使用）",
                        unit.name, sig.name);
                }
            }
        }

        // 2. GJB10157.7.3.1 (R-8-1) & GJB10157.7.3.2 (R-8-2): Always-block tristate enable & internal tristate
        for (const auto& asg : unit.proceduralAssignments) {
            if (!asg.drivesZ) continue;
            // R-8-2: internal signal driven to Z inside always block
            auto sigIt = unit.signals.find(asg.targetKey);
            const bool isOutputOrInout = sigIt != unit.signals.end() && sigIt->second.isPort &&
                (sigIt->second.portDirection == parser::PortDirection::Output ||
                 sigIt->second.portDirection == parser::PortDirection::Inout);
            if (!isOutputOrInout && !asg.targetKey.empty()) {
                emitIrViolation(result, "GJB10157.7.3.2", asg.location,
                    "内部信号 " + asg.targetName + " 在 always 过程块中使用了三态 Z 驱动",
                    unit.name, asg.targetName);
            }
            // R-8-1: combinational expression or combinational net used as tristate enable in always block
            bool combEnable = asg.tristateEnableIsCombExpr;
            std::string combNet;
            if (!combEnable) {
                for (const auto& ek : asg.tristateEnableKeys) {
                    if (auto cr = unit.combReachability.find(ek); cr != unit.combReachability.end() && cr->second.hasCombinationalOp) {
                        combEnable = true;
                        combNet = ek;
                        break;
                    }
                }
            }
            if (combEnable) {
                emitIrViolation(result, "GJB10157.7.3.1", asg.location,
                    combNet.empty()
                        ? ("三态驱动目标 " + asg.targetName + " 的使能条件直接使用了组合逻辑表达式")
                        : ("组合逻辑输出 " + combNet + " 被用作三态缓冲器 " + asg.targetName + " 的使能端"),
                    unit.name, combNet.empty() ? asg.targetName : combNet);
            }
        }

        // 3. GJB10157.7.3.3 (A-8-1): Direct assignment between inout port and input/output port
        for (const auto& asg : unit.continuousAssignments) {
            if (asg.drivesZ || asg.isConditional || asg.rhsIsCombExpr || asg.rhsKeys.size() != 1) continue;
            const auto lhsIt = unit.signals.find(asg.targetKey);
            const auto rhsIt = unit.signals.find(asg.rhsKeys[0]);
            if (lhsIt == unit.signals.end() || rhsIt == unit.signals.end()) continue;
            if (!lhsIt->second.isPort || !rhsIt->second.isPort) continue;
            const bool lhsInout = (lhsIt->second.portDirection == parser::PortDirection::Inout);
            const bool rhsInout = (rhsIt->second.portDirection == parser::PortDirection::Inout);
            const bool lhsUni = (lhsIt->second.portDirection == parser::PortDirection::Input ||
                                 lhsIt->second.portDirection == parser::PortDirection::Output);
            const bool rhsUni = (rhsIt->second.portDirection == parser::PortDirection::Input ||
                                 rhsIt->second.portDirection == parser::PortDirection::Output);
            if ((lhsInout && rhsUni) || (rhsInout && lhsUni)) {
                emitIrViolation(result, "GJB10157.7.3.3", asg.location,
                    "双向端口 " + (lhsInout ? lhsIt->second.name : rhsIt->second.name) +
                        " 直接连接到单向端口 " + (lhsInout ? rhsIt->second.name : lhsIt->second.name),
                    unit.name, lhsInout ? lhsIt->second.name : rhsIt->second.name);
            }
        }

        // 4. GJB10157.9.1.2 (R-10-2): Parameterized assignment width mismatch
        // Supports true cross-module per-instance parameter elaboration!
        if (!unit.constants.empty()) {
            static const std::vector<InstSpecialization> kEmptySpecializations;
            const auto specIt = specializationsByTarget.find(unit.key);
            const auto& specializations =
                (specIt != specializationsByTarget.end()) ? specIt->second : kEmptySpecializations;
            auto checkUnitParamAssigns = [&](const UnitIr& targetUnit, const std::string& instContext) {
                auto checkParamAssign = [&](const AssignmentIr& asg) {
                    if (asg.targetKey.empty() || asg.drivesZ) return;
                    auto lhsInfo = analyzeExpr(targetUnit, asg.lhsBegin, asg.lhsEnd);
                    auto rhsInfo = analyzeExpr(targetUnit, asg.rhsBegin, asg.rhsEnd);
                    if (!lhsInfo.width || !rhsInfo.width || *lhsInfo.width == *rhsInfo.width) return;
                    // Avoid flagging unsized integer literals like `0` or `1` handled by native rules
                    if (asg.rhsEnd == asg.rhsBegin + 1 && (*targetUnit.tokens)[asg.rhsBegin].kind == parser::HdlTokenKind::Number &&
                        (*targetUnit.tokens)[asg.rhsBegin].text.find('\'') == std::string::npos) return;
                    emitIrViolation(result, "GJB10157.9.1.2", asg.location,
                        "参数化赋值两侧位宽不一致" + instContext + "：左值 " + asg.targetName + " 为 " +
                            std::to_string(*lhsInfo.width) + " 位，右值为 " +
                            std::to_string(*rhsInfo.width) + " 位",
                        targetUnit.name, asg.targetName);
                };
                for (const auto& asg : targetUnit.continuousAssignments) checkParamAssign(asg);
                for (const auto& asg : targetUnit.proceduralAssignments) checkParamAssign(asg);
            };
            if (specializations.empty()) {
                checkUnitParamAssigns(unit, "");
            } else {
                const auto idx = TokenIndex::build(*unit.tokens, false);
                for (const auto& spec : specializations) {
                    UnitIr elaborated;
                    elaborated.name = unit.name;
                    elaborated.key = unit.key;
                    elaborated.language = unit.language;
                    elaborated.source = unit.source;
                    elaborated.tokens = unit.tokens;
                    elaborated.beginToken = unit.beginToken;
                    elaborated.endToken = unit.endToken;
                    elaborated.location = unit.location;
                    parseVerilogUnit(elaborated, idx, &spec.overrides);
                    checkUnitParamAssigns(elaborated,
                        "（实例化于 " + spec.parentName + "." + spec.instName + "）");
                }
            }
        }

        // 5. GJB10157.6.2.4 (R-5-4): Internally generated clock/reset without dedicated clock buffer (BUFG/CLKINT)
        std::unordered_set<std::string> emittedR54;
        for (const auto& clk : unit.clockKeys) {
            if (unit.bufferedClockNets.contains(clk)) continue;
            const auto sigIt = unit.signals.find(clk);
            const bool isInputPort = (sigIt != unit.signals.end() && sigIt->second.isPort &&
                                      sigIt->second.portDirection == parser::PortDirection::Input);
            if (isInputPort) continue;
            const bool internallyDriven = unit.registerClockDomain.contains(clk) ||
                                          unit.combReachability.contains(clk);
            if (internallyDriven && emittedR54.insert(clk).second) {
                const auto loc = (sigIt != unit.signals.end()) ? sigIt->second.location : unit.location;
                emitIrViolation(result, "GJB10157.6.2.4", loc,
                    "内部产生时钟信号 " + clk + " 未使用专用时钟缓冲单元（如 BUFG/CLKINT）驱动",
                    unit.name, clk);
            }
        }
        for (const auto& rst : unit.asyncResetKeys) {
            if (unit.bufferedClockNets.contains(rst) || unit.verifiedResetBridges.contains(rst)) continue;
            const auto sigIt = unit.signals.find(rst);
            const bool isInputPort = (sigIt != unit.signals.end() && sigIt->second.isPort &&
                                      sigIt->second.portDirection == parser::PortDirection::Input);
            if (isInputPort) continue;
            const bool internallyDriven = unit.registerClockDomain.contains(rst) ||
                                          unit.combReachability.contains(rst);
            if (internallyDriven && emittedR54.insert(rst).second) {
                const auto loc = (sigIt != unit.signals.end()) ? sigIt->second.location : unit.location;
                emitIrViolation(result, "GJB10157.6.2.4", loc,
                    "内部产生异步复位信号 " + rst + " 未使用专用时钟/全局缓冲单元（如 BUFG/CLKINT）驱动",
                    unit.name, rst);
            }
        }

        // 6. GJB10157.6.1.5 (A-4-2): Clock generation should be in an independent module
        bool hasClockGenLogic = false;
        for (const auto& inst : unit.instances) {
            if (inst.isClockGenPrimitive) { hasClockGenLogic = true; break; }
        }
        if (!hasClockGenLogic) {
            for (const auto& clk : unit.clockKeys) {
                if (unit.registerClockDomain.contains(clk)) { hasClockGenLogic = true; break; }
            }
        }
        if (hasClockGenLogic && !isClockModuleName(unit.name)) {
            std::size_t nonClockRegs = 0;
            for (const auto& reg : unit.registers) {
                if (!unit.clockKeys.contains(reg.regKey) && !isResetLikeName(reg.regKey)) ++nonClockRegs;
            }
            if (nonClockRegs >= 3 || !unit.fsms.empty()) {
                emitIrViolation(result, "GJB10157.6.1.5", unit.location,
                    "模块 " + unit.name + " 同时包含时钟产生逻辑与业务功能逻辑，建议为时钟产生电路创建独立模块",
                    unit.name);
            }
        }

        // 7. GJB10157.6.2.6 (A-5-1): Reset generation should be in an independent module
        bool hasInternalResetGen = false;
        for (const auto& rst : unit.asyncResetKeys) {
            const auto sigIt = unit.signals.find(rst);
            const bool isInputPort = (sigIt != unit.signals.end() && sigIt->second.isPort &&
                                      sigIt->second.portDirection == parser::PortDirection::Input);
            if (!isInputPort && (unit.registerClockDomain.contains(rst) || unit.combReachability.contains(rst))) {
                hasInternalResetGen = true;
                break;
            }
        }
        if (hasInternalResetGen && !isResetModuleName(unit.name)) {
            std::size_t nonResetRegs = 0;
            for (const auto& reg : unit.registers) {
                if (!unit.resetKeys.contains(reg.regKey) && !isResetLikeName(reg.regKey)) ++nonResetRegs;
            }
            if (nonResetRegs >= 3 || !unit.fsms.empty()) {
                emitIrViolation(result, "GJB10157.6.2.6", unit.location,
                    "模块 " + unit.name + " 同时包含复位产生逻辑与业务功能逻辑，建议为复位产生电路创建独立模块",
                    unit.name);
            }
        }

        // 8. GJB10157.10.5 (A-14-2): Minimize bit changes during FSM state transitions (Gray / One-Hot)
        for (const auto& fsm : unit.fsms) {
            recordFsmDiagramSummary(unit, fsm, result);
            if (fsm.stateEncodings.size() < 4) continue;
            // Check if encoding is One-Hot (every state has popcount <= 1)
            bool isOneHot = true;
            for (const auto& [st, val] : fsm.stateEncodings) {
                static_cast<void>(st);
                if (val < 0 || std::popcount(static_cast<std::uint64_t>(val)) > 1) {
                    isOneHot = false;
                    break;
                }
            }
            if (isOneHot) continue;
            std::size_t multiBitTransitions = 0;
            std::size_t maxHamming = 0;
            std::string worstPair;
            for (const auto& tr : fsm.transitions) {
                if (tr.fromState == tr.toState) continue;
                const auto fIt = fsm.stateEncodings.find(tr.fromState);
                const auto tIt = fsm.stateEncodings.find(tr.toState);
                if (fIt == fsm.stateEncodings.end() || tIt == fsm.stateEncodings.end()) continue;
                const auto dist = static_cast<std::size_t>(
                    std::popcount(static_cast<std::uint64_t>(fIt->second ^ tIt->second)));
                if (dist > 1) {
                    ++multiBitTransitions;
                    if (dist > maxHamming) {
                        maxHamming = dist;
                        worstPair = tr.fromState + " -> " + tr.toState;
                    }
                }
            }
            if (multiBitTransitions > 0) {
                emitIrViolation(result, "GJB10157.10.5", fsm.caseLocation,
                    "状态机 " + fsm.stateSignal + " 存在 " + std::to_string(multiBitTransitions) +
                        " 处多位同时翻转的状态转换（如 " + worstPair + "，变化 " +
                        std::to_string(maxHamming) + " 位），建议改用格雷码或独热码编码",
                    unit.name, fsm.stateSignal);
            }
        }

        // 9. Chapter 11 Asynchronous Logic / CDC Rules: R-15-1, R-15-2, R-15-3!
        if (unit.clockKeys.size() >= 2) {
            // Index registers by key for fast lookup
            std::unordered_map<std::string, const SequentialRegisterIr*> regByKey;
            for (const auto& reg : unit.registers) regByKey[reg.regKey] = &reg;

            // Identify 1st-stage async capture FFs: reg in clkB whose direct source OR comb-reached source is in clkA != clkB
            struct AsyncCaptureInfo {
                std::string srcClock;
                std::string srcSignal;
                bool hasCombBeforeStage1{false};
                bool isShiftSync{false};
                bool isGray{false};
                bool isMultiBitNonGray{false};
            };
            std::unordered_map<std::string, AsyncCaptureInfo> firstStageSyncs;

            for (const auto& reg : unit.registers) {
                bool foundAsyncComb = false;
                std::string asyncSrcSig;
                std::string asyncSrcClk;
                bool foundDirectAsync = false;

                for (const auto& srcKey : reg.dataSourceKeys) {
                    if (srcKey == reg.regKey) continue;
                    // Direct FF in another clock domain
                    if (auto domIt = unit.registerClockDomain.find(srcKey);
                        domIt != unit.registerClockDomain.end() && domIt->second.first != reg.clockKey) {
                        asyncSrcClk = domIt->second.first;
                        asyncSrcSig = srcKey;
                        if (reg.rhsHasCombLogic) {
                            foundAsyncComb = true;
                        } else {
                            foundDirectAsync = true;
                        }
                        continue;
                    }
                    // Signal driven through combinational logic from another clock domain
                    if (auto crIt = unit.combReachability.find(srcKey); crIt != unit.combReachability.end()) {
                        for (const auto& originKey : crIt->second.sourceKeys) {
                            if (auto domIt = unit.registerClockDomain.find(originKey);
                                domIt != unit.registerClockDomain.end() && domIt->second.first != reg.clockKey) {
                                asyncSrcClk = domIt->second.first;
                                asyncSrcSig = srcKey;
                                if (crIt->second.hasCombinationalOp || reg.rhsHasCombLogic) {
                                    foundAsyncComb = true;
                                } else {
                                    foundDirectAsync = true;
                                }
                            }
                        }
                    }
                }

                // R-15-1 (GJB10157.11.1): 禁止在异步时钟区域内放置组合逻辑电路
                if (foundAsyncComb || foundDirectAsync) {
                    std::string exemptStatus;
                    if (areClocksExemptByConstraints(constraints, asyncSrcClk, reg.clockName, exemptStatus)) {
                        addUniqueCdcSummary(result, {unit.name, asyncSrcClk, reg.clockName, asyncSrcSig,
                            exemptStatus, reg.location});
                        continue;
                    }
                    const bool isGray = isGrayEncodedSource(unit, asyncSrcSig);
                    const auto srcSigIt = unit.signals.find(asyncSrcSig);
                    const bool isMultiBitNonGray = !isGray && srcSigIt != unit.signals.end() &&
                        srcSigIt->second.width && *srcSigIt->second.width >= 2;
                    // Detect Verilog shift-register 2-FF synchronizer: `sync_r <= {sync_r[0], async_in};`
                    const bool isShiftSync = foundDirectAsync && !foundAsyncComb && !reg.rhsHasCombLogic &&
                        !reg.hasEnableFeedback && reg.isShiftRegisterSync;
                    if (foundAsyncComb) {
                        emitIrViolation(result, "GJB10157.11.1", reg.location,
                            "跨时钟域信号 " + asyncSrcSig + "（源时钟 " + asyncSrcClk +
                                " -> 目标时钟 " + reg.clockName + "）在进入同步寄存器 " +
                                reg.regName + " 前存在组合逻辑电路",
                            unit.name, reg.regName);
                        addUniqueCdcSummary(result, {unit.name, asyncSrcClk, reg.clockName, asyncSrcSig,
                            "comb-in-cdc", reg.location});
                        firstStageSyncs[reg.regKey] = {asyncSrcClk, asyncSrcSig, true, false, isGray, isMultiBitNonGray};
                    } else if (foundDirectAsync) {
                        firstStageSyncs[reg.regKey] = {asyncSrcClk, asyncSrcSig, false, isShiftSync, isGray, isMultiBitNonGray};
                    }
                }
            }

            // Determine which 1st-stage sync FFs have a clean 2nd-stage sync FF (`sync2 <= sync1;` with no comb ops)
            std::unordered_set<std::string> cleanSyncedFirstStages;
            for (const auto& reg : unit.registers) {
                if (!reg.rhsHasCombLogic && reg.directFromSingleSignal &&
                    firstStageSyncs.contains(reg.directSourceKey)) {
                    const auto* s1 = regByKey[reg.directSourceKey];
                    if (s1 && s1->clockKey == reg.clockKey) {
                        cleanSyncedFirstStages.insert(reg.directSourceKey);
                    }
                }
            }

            // Record truthful synchronized vs unsynchronized status for direct async captures
            for (const auto& [s1Key, info] : firstStageSyncs) {
                if (info.hasCombBeforeStage1) continue;
                const auto* s1 = regByKey[s1Key];
                if (!s1) continue;
                const bool synced2FF = info.isShiftSync || cleanSyncedFirstStages.contains(s1Key);
                std::string status;
                if (!synced2FF) {
                    status = "unsynchronized";
                } else if (info.isGray) {
                    status = "gray-synchronized";
                } else if (info.isMultiBitNonGray) {
                    status = "multi-bit-skew-risk";
                } else {
                    status = "synchronized";
                }
                addUniqueCdcSummary(result, {unit.name, info.srcClock, s1->clockName, info.srcSignal,
                    status, s1->location});
            }

            // R-15-2 (GJB10157.11.2): 禁止在第一级同步寄存器和第二级同步寄存器间插入组合逻辑电路
            for (const auto& reg : unit.registers) {
                if (firstStageSyncs.contains(reg.regKey)) continue;
                for (const auto& srcKey : reg.dataSourceKeys) {
                    // Direct comb expression reading stage-1 sync FF (e.g. `sync2 <= sync1 ^ d1;`)
                    if (auto fIt = firstStageSyncs.find(srcKey); fIt != firstStageSyncs.end()) {
                        const auto* s1 = regByKey[srcKey];
                        if (s1 && s1->clockKey == reg.clockKey && reg.rhsHasCombLogic) {
                            emitIrViolation(result, "GJB10157.11.2", reg.location,
                                "第一级同步寄存器 " + s1->regName + " 与第二级寄存器 " +
                                    reg.regName + " 之间插入了组合逻辑电路",
                                unit.name, reg.regName);
                            break;
                        }
                    }
                    // Indirect comb net between stage-1 sync FF and stage-2 FF (`assign mid = sync1 & en; sync2 <= mid;`)
                    if (auto crIt = unit.combReachability.find(srcKey);
                        crIt != unit.combReachability.end() && crIt->second.hasCombinationalOp) {
                        for (const auto& originKey : crIt->second.sourceKeys) {
                            if (firstStageSyncs.contains(originKey)) {
                                const auto* s1 = regByKey[originKey];
                                if (s1 && s1->clockKey == reg.clockKey) {
                                    emitIrViolation(result, "GJB10157.11.2", reg.location,
                                        "第一级同步寄存器 " + s1->regName + " 经组合逻辑 " + srcKey +
                                            " 连接到后级寄存器 " + reg.regName,
                                        unit.name, reg.regName);
                                    break;
                                }
                            }
                        }
                    }
                }
            }

            // R-15-3 (GJB10157.11.3): 异步时钟内第一级同步寄存器之后禁止出现反馈环路
            for (const auto& [s1Key, info] : firstStageSyncs) {
                if (info.isShiftSync) continue; // Shift-register 2-FF sync (`sync_r <= {sync_r[0], in};`) is not feedback
                const auto* s1 = regByKey[s1Key];
                if (!s1) continue;
                bool hasFeedback = s1->hasEnableFeedback;
                if (!hasFeedback) {
                    // Check indirect combinational feedback from s1 back into s1's D-input
                    for (const auto& dk : s1->dataSourceKeys) {
                        if (dk == s1Key) { hasFeedback = true; break; }
                        if (auto crIt = unit.combReachability.find(dk);
                            crIt != unit.combReachability.end() && crIt->second.sourceKeys.contains(s1Key)) {
                            hasFeedback = true;
                            break;
                        }
                    }
                }
                if (hasFeedback) {
                    emitIrViolation(result, "GJB10157.11.3", s1->location,
                        "异步时钟域第一级同步寄存器 " + s1->regName +
                            " 存在反馈环路（如使能保持多路器或组合反馈），可能导致亚稳态循环传播",
                        unit.name, s1->regName);
                    addUniqueCdcSummary(result, {unit.name, info.srcClock, s1->clockName, info.srcSignal,
                        "stage1-feedback", s1->location});
                }
            }
        }
        recordModuleComplexity(unit, result);
    }
    analyzeHierarchicalIrCdc(design, constraints, result);
}

// ============================================================================
// Industrial VHDL GJB 9765-2020 Rule Evaluator
// ============================================================================

void evaluateIndustrialVhdlRules(
    const DesignIr& design,
    const AnalysisOptions& options,
    AnalysisResult& result,
    const project::ConstraintModel* constraints) {
    static_cast<void>(options);

    // GJB9765.4.12.b (R-12-2): 禁止时序约束存在冲突（来自 XDC/SDC/UCF 约束解析器）
    if (constraints && !constraints->empty()) {
        for (const auto& conflict : constraints->conflicts) {
            emitIrViolation(result, "GJB9765.4.12.b",
                {conflict.file, conflict.line, 1, 0},
                "时序约束冲突：" + conflict.message);
        }
    }

    for (const auto& unit : design.units) {
        if (unit.language != core::HdlLanguage::Vhdl) continue;
        if (!unit.source || !unit.tokens) continue;

        // GJB9765.4.12.d (A-12-1): 应对所有时钟设置周期约束（当提供约束文件时自动检查）
        if (constraints && !constraints->empty()) {
            for (const auto& clkKey : unit.clockKeys) {
                const auto sigIt = unit.signals.find(clkKey);
                const std::string clkName = (sigIt != unit.signals.end()) ? sigIt->second.name : clkKey;
                if (!constraints->hasPeriodConstraint(clkName)) {
                    const auto loc = (sigIt != unit.signals.end()) ? sigIt->second.location : unit.location;
                    emitIrViolation(result, "GJB9765.4.12.d", loc,
                        "时钟信号 " + clkName + " 在时序约束文件中缺少周期约束（create_clock / TIMESPEC）",
                        unit.name, clkName);
                }
            }
        }

        // 1. GJB9765.4.2.f (A-2-3): Concurrent conditional signal assignment latches outside process!
        // Catches exact GJB 9765 PDF example: `data_reg <= data_in when en_in = '1' else data_reg;`
        for (const auto& asg : unit.continuousAssignments) {
            if (asg.missingElse) {
                emitIrViolation(result, "GJB9765.4.2.f", asg.location,
                    "并发条件信号赋值缺少 ELSE 分支，可能产生非预期锁存器：" + asg.targetName,
                    unit.name, asg.targetName);
            } else if (asg.selfHoldElse) {
                emitIrViolation(result, "GJB9765.4.2.f", asg.location,
                    "并发条件信号赋值的 ELSE 分支保持目标原值，产生非预期锁存器：" + asg.targetName,
                    unit.name, asg.targetName);
            }
        }

        // 2. GJB9765.4.9.d.1 (R-9-5): Unsynchronized VHDL CDC across clock domains
        if (unit.clockKeys.size() >= 2) {
            std::unordered_map<std::string, const SequentialRegisterIr*> regByKey;
            for (const auto& reg : unit.registers) regByKey[reg.regKey] = &reg;

            // Detect valid 2-FF synchronizers in clkB: sync1 <= src_clkA (direct), sync2 <= sync1 (direct, same clkB)
            std::unordered_set<std::string> syncedStage1;
            for (const auto& reg : unit.registers) {
                if (!reg.rhsHasCombLogic && reg.directFromSingleSignal) {
                    if (auto s1It = regByKey.find(reg.directSourceKey); s1It != regByKey.end()) {
                        const auto* s1 = s1It->second;
                        if (s1->clockKey == reg.clockKey && !s1->rhsHasCombLogic && s1->directFromSingleSignal) {
                            if (auto srcDom = unit.registerClockDomain.find(s1->directSourceKey);
                                srcDom != unit.registerClockDomain.end() && srcDom->second.first != reg.clockKey) {
                                syncedStage1.insert(s1->regKey);
                            }
                        }
                    }
                }
            }

            std::unordered_set<std::string> reportedCdc;
            for (const auto& reg : unit.registers) {
                if (syncedStage1.contains(reg.regKey)) {
                    if (const auto srcDom = unit.registerClockDomain.find(reg.directSourceKey);
                        srcDom != unit.registerClockDomain.end()) {
                        const bool isGray = isGrayEncodedSource(unit, reg.directSourceKey);
                        const auto sIt = unit.signals.find(reg.directSourceKey);
                        const bool isMultiBitNonGray = !isGray && sIt != unit.signals.end() &&
                            sIt->second.width && *sIt->second.width >= 2;
                        const std::string status = isGray ? "gray-synchronized"
                            : (isMultiBitNonGray ? "multi-bit-skew-risk" : "synchronized");
                        addUniqueCdcSummary(result, {unit.name, srcDom->second.first, reg.clockName,
                            reg.directSourceKey, status, reg.location});
                    }
                    continue; // Valid 1st stage of a 2-FF synchronizer!
                }
                for (const auto& srcKey : reg.dataSourceKeys) {
                    if (srcKey == reg.regKey) continue;
                    // Direct cross-domain read without 2-FF sync
                    if (auto domIt = unit.registerClockDomain.find(srcKey);
                        domIt != unit.registerClockDomain.end() && domIt->second.first != reg.clockKey) {
                        std::string exemptStatus;
                        if (areClocksExemptByConstraints(constraints, domIt->second.first, reg.clockName, exemptStatus)) {
                            addUniqueCdcSummary(result, {unit.name, domIt->second.first, reg.clockName,
                                srcKey, exemptStatus, reg.location});
                            continue;
                        }
                        const std::string dedupKey = srcKey + "->" + reg.regKey;
                        if (reportedCdc.insert(dedupKey).second) {
                            emitIrViolation(result, "GJB9765.4.9.d.1", reg.location,
                                "跨时钟域信号 " + srcKey + "（时钟域 " + domIt->second.first +
                                    " -> " + reg.clockName + "）在寄存器 " + reg.regName +
                                    " 处缺少两级寄存器同步措施",
                                unit.name, srcKey);
                            addUniqueCdcSummary(result, {unit.name, domIt->second.first, reg.clockName,
                                srcKey, "unsynchronized", reg.location});
                        }
                    } else if (auto crIt = unit.combReachability.find(srcKey); crIt != unit.combReachability.end()) {
                        for (const auto& originKey : crIt->second.sourceKeys) {
                            if (auto domIt = unit.registerClockDomain.find(originKey);
                                domIt != unit.registerClockDomain.end() && domIt->second.first != reg.clockKey) {
                                std::string exemptStatus;
                                if (areClocksExemptByConstraints(constraints, domIt->second.first, reg.clockName, exemptStatus)) {
                                    addUniqueCdcSummary(result, {unit.name, domIt->second.first, reg.clockName,
                                        originKey, exemptStatus, reg.location});
                                    continue;
                                }
                                const std::string dedupKey = originKey + "->" + reg.regKey;
                                if (reportedCdc.insert(dedupKey).second) {
                                    emitIrViolation(result, "GJB9765.4.9.d.1", reg.location,
                                        "跨时钟域信号 " + originKey + "（时钟域 " + domIt->second.first +
                                            " -> " + reg.clockName + "）经组合逻辑 " + srcKey +
                                            " 连接到寄存器 " + reg.regName + " 且缺少同步措施",
                                        unit.name, originKey);
                                    addUniqueCdcSummary(result, {unit.name, domIt->second.first, reg.clockName,
                                        originKey, "comb-in-cdc", reg.location});
                                }
                            }
                        }
                    }
                }
            }
        }

        // 4. GJB9765.4.9.f (A-9-2): Internal/generated VHDL clock without global clock buffer (BUFG/CLKINT)
        for (const auto& clk : unit.clockKeys) {
            if (unit.bufferedClockNets.contains(clk)) continue;
            const auto sigIt = unit.signals.find(clk);
            const bool isInputPort = (sigIt != unit.signals.end() && sigIt->second.isPort &&
                                      sigIt->second.portDirection == parser::PortDirection::Input);
            if (!isInputPort && (unit.registerClockDomain.contains(clk) || unit.combReachability.contains(clk))) {
                const auto loc = (sigIt != unit.signals.end()) ? sigIt->second.location : unit.location;
                emitIrViolation(result, "GJB9765.4.9.f", loc,
                    "内部时钟信号 " + (sigIt != unit.signals.end() ? sigIt->second.name : clk) +
                        " 宜通过全局时钟缓冲网络（如 BUFG/CLKINT）驱动",
                    unit.name, sigIt != unit.signals.end() ? sigIt->second.name : clk);
            }
        }

        // 5. GJB9765.4.10.g (A-10-3): Internal/generated VHDL async reset without global network (BUFG/CLKINT)
        for (const auto& rst : unit.asyncResetKeys) {
            if (unit.bufferedClockNets.contains(rst) || unit.verifiedResetBridges.contains(rst)) continue;
            const auto sigIt = unit.signals.find(rst);
            const bool isInputPort = (sigIt != unit.signals.end() && sigIt->second.isPort &&
                                      sigIt->second.portDirection == parser::PortDirection::Input);
            if (!isInputPort && (unit.registerClockDomain.contains(rst) || unit.combReachability.contains(rst))) {
                const auto loc = (sigIt != unit.signals.end()) ? sigIt->second.location : unit.location;
                emitIrViolation(result, "GJB9765.4.10.g", loc,
                    "内部复位信号 " + (sigIt != unit.signals.end() ? sigIt->second.name : rst) +
                        " 宜接入全局缓冲网络（如 BUFG/CLKINT）",
                    unit.name, sigIt != unit.signals.end() ? sigIt->second.name : rst);
            }
        }

        // 6. GJB9765.4.11.b (R-11-2): VHDL FSM must set safe synthesis attribute (`syn_encoding = "safe, ..."`)
        std::unordered_set<std::string> reportedFsmSafe;
        for (const auto& fsm : unit.fsms) {
            recordFsmDiagramSummary(unit, fsm, result);
            if (!fsm.hasSafeAttribute && reportedFsmSafe.insert(asciiLower(fsm.stateSignal)).second) {
                emitIrViolation(result, "GJB9765.4.11.b", fsm.stateDeclLocation,
                    "状态机状态信号 " + fsm.stateSignal +
                        " 缺少安全综合属性设置（如 attribute syn_encoding of ... is \"safe, ...\"）",
                    unit.name, fsm.stateSignal);
            }
        }
        recordModuleComplexity(unit, result);
    }
    analyzeHierarchicalIrCdc(design, constraints, result);
}

void populateVisualDesignSummaries(
    const DesignIr& design,
    const project::ConstraintModel* constraints,
    AnalysisResult& result) {
    for (const auto& unit : design.units) {
        for (const auto& fsm : unit.fsms) {
            recordFsmDiagramSummary(unit, fsm, result);
        }
        if (unit.clockKeys.size() < 2) continue;
        std::unordered_map<std::string, const SequentialRegisterIr*> regByKey;
        for (const auto& reg : unit.registers) regByKey[reg.regKey] = &reg;
        for (const auto& reg : unit.registers) {
            for (const auto& srcKey : reg.dataSourceKeys) {
                if (srcKey == reg.regKey) continue;
                if (const auto domIt = unit.registerClockDomain.find(srcKey);
                    domIt != unit.registerClockDomain.end() && domIt->second.first != reg.clockKey) {
                    std::string status = isGrayEncodedSource(unit, srcKey) ? "gray-synchronized" : "unsynchronized";
                    std::string exempt;
                    if (areClocksExemptByConstraints(constraints, domIt->second.first, reg.clockName, exempt)) {
                        status = exempt;
                    } else if (reg.rhsHasCombLogic) {
                        status = "comb-in-cdc";
                    } else if (reg.directFromSingleSignal) {
                        // Check if any downstream register in same domain reads reg directly
                        for (const auto& dst : unit.registers) {
                            if (dst.clockKey == reg.clockKey && !dst.rhsHasCombLogic &&
                                dst.directFromSingleSignal && dst.directSourceKey == reg.regKey) {
                                status = isGrayEncodedSource(unit, srcKey) ? "gray-synchronized" : "synchronized";
                                break;
                            }
                        }
                    }
                    addUniqueCdcSummary(result, {unit.name, domIt->second.first, reg.clockName,
                        srcKey, status, reg.location});
                }
            }
        }
        recordModuleComplexity(unit, result);
    }
    analyzeHierarchicalIrCdc(design, constraints, result);
}

} // namespace fpga::analysis::ir
