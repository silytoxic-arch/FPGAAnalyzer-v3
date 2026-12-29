#pragma once

#include "parser/design_parser.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstddef>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fpga::analysis::detail {

struct ResolvedModuleParamEnv {
    std::map<std::string, std::int64_t> overrides;
    std::set<std::string> unknownParams;

    bool operator<(const ResolvedModuleParamEnv& other) const {
        if (overrides != other.overrides) return overrides < other.overrides;
        return unknownParams < other.unknownParams;
    }
    bool operator==(const ResolvedModuleParamEnv& other) const = default;
};

namespace param_detail {

inline std::size_t afterBalancedTok(const std::vector<parser::HdlToken>& tokens,
                                    std::size_t open, std::string_view l, std::string_view r) {
    if (open >= tokens.size() || tokens[open].text != l) return open;
    int depth = 0;
    for (std::size_t i = open; i < tokens.size(); ++i) {
        if (tokens[i].text == l) ++depth;
        else if (tokens[i].text == r) {
            --depth;
            if (depth == 0) return i + 1;
        }
    }
    return tokens.size();
}

inline std::optional<std::int64_t> parseVerilogIntLiteral(std::string_view raw) {
    std::string clean;
    clean.reserve(raw.size());
    for (char c : raw) {
        if (c != '_') clean.push_back(c);
    }
    if (clean.empty()) return std::nullopt;
    const auto tick = clean.find('\'');
    if (tick == std::string::npos) {
        try {
            std::size_t idx = 0;
            const long long v = std::stoll(clean, &idx, 10);
            if (idx != clean.size()) return std::nullopt;
            return static_cast<std::int64_t>(v);
        } catch (...) {
            return std::nullopt;
        }
    }
    if (tick + 1 >= clean.size()) return std::nullopt;
    std::size_t pos = tick + 1;
    if (clean[pos] == 's' || clean[pos] == 'S') ++pos;
    if (pos >= clean.size()) return std::nullopt;
    const char baseCh = static_cast<char>(std::tolower(static_cast<unsigned char>(clean[pos])));
    int base = 0;
    if (baseCh == 'b') base = 2;
    else if (baseCh == 'o') base = 8;
    else if (baseCh == 'd') base = 10;
    else if (baseCh == 'h') base = 16;
    else if (baseCh == '0' && pos + 1 == clean.size()) return 0;
    else return std::nullopt; // '1, 'x, 'z unsized fill -> not a plain integer constant
    const std::string digits = clean.substr(pos + 1);
    if (digits.empty()) return std::nullopt;
    for (char c : digits) {
        const char lc = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (lc == 'x' || lc == 'z' || lc == '?') return std::nullopt;
    }
    try {
        std::size_t idx = 0;
        const unsigned long long v = std::stoull(digits, &idx, base);
        if (idx != digits.size()) return std::nullopt;
        return static_cast<std::int64_t>(v);
    } catch (...) {
        return std::nullopt;
    }
}

inline std::optional<std::int64_t> evalVerilogConstTokens(
    const std::vector<parser::HdlToken>& tokens,
    std::size_t begin, std::size_t end,
    const std::map<std::string, std::int64_t>* params) {
    while (begin < end && tokens[begin].text == "(" &&
           afterBalancedTok(tokens, begin, "(", ")") == end) {
        ++begin;
        --end;
    }
    if (begin >= end || end > tokens.size()) return std::nullopt;

    auto isUnaryContext = [&](std::size_t idx) {
        if (idx == begin) return true;
        const auto& prev = tokens[idx - 1].text;
        return prev == "+" || prev == "-" || prev == "*" || prev == "/" || prev == "%" ||
               prev == "**" || prev == "<<" || prev == ">>" || prev == "<<<" || prev == ">>>" ||
               prev == "(" || prev == "[" || prev == "{" || prev == "?" || prev == ":" ||
               prev == "&&" || prev == "||" || prev == "&" || prev == "|" || prev == "^" ||
               prev == "~^" || prev == "^~" || prev == "==" || prev == "!=" ||
               prev == "===" || prev == "!==" || prev == "<" || prev == "<=" ||
               prev == ">" || prev == ">=" || prev == "~" || prev == "!";
    };

    // 1. Ternary: cond ? t : f (right-associative; find outermost '?')
    {
        int depth = 0;
        for (std::size_t idx = begin; idx < end; ++idx) {
            const auto& t = tokens[idx].text;
            if (t == "(" || t == "[" || t == "{") ++depth;
            else if (t == ")" || t == "]" || t == "}") --depth;
            else if (depth == 0 && t == "?") {
                int qDepth = 0;
                int bDepth = 0;
                for (std::size_t k = idx + 1; k < end; ++k) {
                    const auto& kt = tokens[k].text;
                    if (kt == "(" || kt == "[" || kt == "{") ++bDepth;
                    else if (kt == ")" || kt == "]" || kt == "}") --bDepth;
                    else if (bDepth == 0) {
                        if (kt == "?") ++qDepth;
                        else if (kt == ":") {
                            if (qDepth == 0) {
                                const auto cv = evalVerilogConstTokens(tokens, begin, idx, params);
                                if (!cv) return std::nullopt;
                                return (*cv != 0)
                                    ? evalVerilogConstTokens(tokens, idx + 1, k, params)
                                    : evalVerilogConstTokens(tokens, k + 1, end, params);
                            }
                            --qDepth;
                        }
                    }
                }
                return std::nullopt;
            }
        }
    }

    // Helper for left-associative binary operators (scan right-to-left at depth 0)
    auto scanBinary = [&](const auto& pred, const auto& apply) -> std::optional<std::optional<std::int64_t>> {
        int depth = 0;
        for (std::size_t i = end; i > begin; --i) {
            const std::size_t idx = i - 1;
            const auto& t = tokens[idx].text;
            if (t == ")" || t == "]" || t == "}") ++depth;
            else if (t == "(" || t == "[" || t == "{") --depth;
            else if (depth == 0 && idx > begin && pred(idx, t)) {
                const auto lv = evalVerilogConstTokens(tokens, begin, idx, params);
                const auto rv = evalVerilogConstTokens(tokens, idx + 1, end, params);
                if (!lv || !rv) return std::optional<std::int64_t>{std::nullopt};
                return apply(t, *lv, *rv);
            }
        }
        return std::nullopt;
    };

    // 2. Logical OR
    if (auto r = scanBinary(
            [](std::size_t, const std::string& t) { return t == "||"; },
            [](const std::string&, std::int64_t l, std::int64_t rv) -> std::optional<std::int64_t> {
                return (l != 0 || rv != 0) ? 1 : 0;
            })) return *r;

    // 3. Logical AND
    if (auto r = scanBinary(
            [](std::size_t, const std::string& t) { return t == "&&"; },
            [](const std::string&, std::int64_t l, std::int64_t rv) -> std::optional<std::int64_t> {
                return (l != 0 && rv != 0) ? 1 : 0;
            })) return *r;

    // 4. Bitwise OR
    if (auto r = scanBinary(
            [&](std::size_t idx, const std::string& t) { return t == "|" && !isUnaryContext(idx); },
            [](const std::string&, std::int64_t l, std::int64_t rv) -> std::optional<std::int64_t> {
                return static_cast<std::int64_t>(static_cast<std::uint64_t>(l) | static_cast<std::uint64_t>(rv));
            })) return *r;

    // 5. Bitwise XOR / XNOR
    if (auto r = scanBinary(
            [&](std::size_t idx, const std::string& t) {
                return (t == "^" || t == "^~" || t == "~^") && !isUnaryContext(idx);
            },
            [](const std::string& t, std::int64_t l, std::int64_t rv) -> std::optional<std::int64_t> {
                const auto x = static_cast<std::uint64_t>(l) ^ static_cast<std::uint64_t>(rv);
                return static_cast<std::int64_t>(t == "^" ? x : ~x);
            })) return *r;

    // 6. Bitwise AND
    if (auto r = scanBinary(
            [&](std::size_t idx, const std::string& t) { return t == "&" && !isUnaryContext(idx); },
            [](const std::string&, std::int64_t l, std::int64_t rv) -> std::optional<std::int64_t> {
                return static_cast<std::int64_t>(static_cast<std::uint64_t>(l) & static_cast<std::uint64_t>(rv));
            })) return *r;

    // 7. Equality
    if (auto r = scanBinary(
            [](std::size_t, const std::string& t) { return t == "==" || t == "!=" || t == "===" || t == "!=="; },
            [](const std::string& t, std::int64_t l, std::int64_t rv) -> std::optional<std::int64_t> {
                const bool eq = (l == rv);
                return (t == "==" || t == "===") ? (eq ? 1 : 0) : (eq ? 0 : 1);
            })) return *r;

    // 8. Relational
    if (auto r = scanBinary(
            [](std::size_t, const std::string& t) { return t == "<" || t == "<=" || t == ">" || t == ">="; },
            [](const std::string& t, std::int64_t l, std::int64_t rv) -> std::optional<std::int64_t> {
                if (t == "<") return l < rv ? 1 : 0;
                if (t == "<=") return l <= rv ? 1 : 0;
                if (t == ">") return l > rv ? 1 : 0;
                return l >= rv ? 1 : 0;
            })) return *r;

    // 9. Shifts
    if (auto r = scanBinary(
            [](std::size_t, const std::string& t) { return t == "<<" || t == ">>" || t == "<<<" || t == ">>>"; },
            [](const std::string& t, std::int64_t l, std::int64_t rv) -> std::optional<std::int64_t> {
                if (rv < 0 || rv >= 64) return std::nullopt;
                if (t == "<<" || t == "<<<") return static_cast<std::int64_t>(static_cast<std::uint64_t>(l) << rv);
                if (t == ">>") return static_cast<std::int64_t>(static_cast<std::uint64_t>(l) >> rv);
                return l >> rv;
            })) return *r;

    // 10. Additive
    if (auto r = scanBinary(
            [&](std::size_t idx, const std::string& t) { return (t == "+" || t == "-") && !isUnaryContext(idx); },
            [](const std::string& t, std::int64_t l, std::int64_t rv) -> std::optional<std::int64_t> {
                return t == "+" ? (l + rv) : (l - rv);
            })) return *r;

    // 11. Multiplicative
    if (auto r = scanBinary(
            [](std::size_t, const std::string& t) { return t == "*" || t == "/" || t == "%"; },
            [](const std::string& t, std::int64_t l, std::int64_t rv) -> std::optional<std::int64_t> {
                if (t == "/") { if (rv == 0) return std::nullopt; return l / rv; }
                if (t == "%") { if (rv == 0) return std::nullopt; return l % rv; }
                return l * rv;
            })) return *r;

    // 12. Power **
    if (auto r = scanBinary(
            [](std::size_t, const std::string& t) { return t == "**"; },
            [](const std::string&, std::int64_t l, std::int64_t rv) -> std::optional<std::int64_t> {
                if (rv < 0 || rv > 62) return std::nullopt;
                std::int64_t acc = 1;
                for (std::int64_t k = 0; k < rv; ++k) acc *= l;
                return acc;
            })) return *r;

    // 13. Unary operators
    if (tokens[begin].text == "-" && begin + 1 < end) {
        const auto v = evalVerilogConstTokens(tokens, begin + 1, end, params);
        return v ? std::optional<std::int64_t>(-*v) : std::nullopt;
    }
    if (tokens[begin].text == "+" && begin + 1 < end) {
        return evalVerilogConstTokens(tokens, begin + 1, end, params);
    }
    if (tokens[begin].text == "~" && begin + 1 < end) {
        const auto v = evalVerilogConstTokens(tokens, begin + 1, end, params);
        return v ? std::optional<std::int64_t>(~*v) : std::nullopt;
    }
    if (tokens[begin].text == "!" && begin + 1 < end) {
        const auto v = evalVerilogConstTokens(tokens, begin + 1, end, params);
        return v ? std::optional<std::int64_t>(*v == 0 ? 1 : 0) : std::nullopt;
    }

    // 14. System constant functions: $clog2(expr)
    if (tokens[begin].text == "$clog2" && begin + 2 < end && tokens[begin + 1].text == "(" &&
        afterBalancedTok(tokens, begin + 1, "(", ")") == end) {
        const auto v = evalVerilogConstTokens(tokens, begin + 2, end - 1, params);
        if (!v || *v < 0) return std::nullopt;
        if (*v <= 1) return 0;
        std::uint64_t n = static_cast<std::uint64_t>(*v - 1);
        std::int64_t bits = 0;
        while (n > 0) { ++bits; n >>= 1; }
        return bits;
    }

    // 15. Atomic literal or parameter identifier
    if (begin + 1 == end) {
        if (tokens[begin].kind == parser::HdlTokenKind::Number) {
            return parseVerilogIntLiteral(tokens[begin].text);
        }
        if (tokens[begin].kind == parser::HdlTokenKind::Identifier && params) {
            if (const auto it = params->find(tokens[begin].text); it != params->end()) {
                return it->second;
            }
        }
    }
    return std::nullopt;
}

} // namespace param_detail

class VerilogProjectParamEnvs {
public:
    static VerilogProjectParamEnvs build(
        const std::vector<const std::vector<parser::HdlToken>*>& fileTokens,
        const std::optional<std::string>& topModule = std::nullopt) {
        VerilogProjectParamEnvs out;
        out.buildImpl(fileTokens, topModule);
        return out;
    }

    [[nodiscard]] bool hasResolvedEnvs(const std::string& moduleName) const {
        const auto it = envsByModule_.find(moduleName);
        return it != envsByModule_.end() && !it->second.empty();
    }

    [[nodiscard]] const std::vector<ResolvedModuleParamEnv>& envsFor(const std::string& moduleName) const {
        static const std::vector<ResolvedModuleParamEnv> kDefault{ResolvedModuleParamEnv{}};
        const auto it = envsByModule_.find(moduleName);
        if (it == envsByModule_.end() || it->second.empty()) return kDefault;
        return it->second;
    }

    [[nodiscard]] bool isUnreachableFromTop(const std::string& moduleName) const {
        return unreachableModules_.contains(moduleName);
    }

private:
    struct ParamDeclInfo {
        std::string name;
        bool overridable{false};
        bool hasDefault{false};
        std::size_t fileIdx{0};
        std::size_t exprBegin{0};
        std::size_t exprEnd{0};
    };

    struct GenGuard {
        std::size_t fileIdx{0};
        std::size_t condBegin{0};
        std::size_t condEnd{0};
        bool negated{false};
    };

    struct OverrideArg {
        bool named{false};
        std::string formal; // non-empty when named
        bool emptyValue{false};
        std::size_t exprBegin{0};
        std::size_t exprEnd{0};
    };

    struct InstSite {
        std::string target;
        std::size_t fileIdx{0};
        bool hasOverrides{false};
        bool malformedOverrides{false};
        std::vector<OverrideArg> overrides;
        std::vector<GenGuard> genGuards;
    };

    struct ModuleInfo {
        std::string name;
        std::size_t fileIdx{0};
        std::size_t begin{0};
        std::size_t headerEnd{0};
        std::size_t end{0};
        bool hasAnsiParamList{false};
        std::vector<ParamDeclInfo> decls;
        std::vector<std::string> overridableOrder;
        std::vector<InstSite> instances;
    };

    std::map<std::string, std::vector<ResolvedModuleParamEnv>> envsByModule_;
    std::set<std::string> unreachableModules_;

    static bool isKeywordNotModule(const std::string& w) {
        static const std::set<std::string> kKw{
            "module", "endmodule", "macromodule", "interface", "endinterface", "package", "endpackage",
            "program", "endprogram", "class", "endclass", "function", "endfunction", "task", "endtask",
            "always", "always_ff", "always_comb", "always_latch", "initial", "final", "assign",
            "wire", "reg", "logic", "bit", "byte", "shortint", "int", "longint", "integer", "time",
            "realtime", "real", "shortreal", "tri", "tri0", "tri1", "wand", "wor", "supply0", "supply1",
            "input", "output", "inout", "ref", "signed", "unsigned", "var", "const", "static", "automatic",
            "parameter", "localparam", "defparam", "specparam", "genvar", "typedef", "struct", "union",
            "enum", "import", "export", "begin", "end", "if", "else", "for", "while", "repeat", "forever",
            "case", "casex", "casez", "endcase", "default", "generate", "endgenerate", "property",
            "endproperty", "sequence", "endsequence", "assert", "assume", "cover", "restrict",
            "clocking", "endclocking", "specify", "endspecify", "primitive", "endprimitive",
            "and", "nand", "or", "nor", "xor", "xnor", "buf", "not", "bufif0", "bufif1", "notif0",
            "notif1", "nmos", "pmos", "cmos", "rnmos", "rpmos", "rcmos", "tran", "tranif0", "tranif1",
            "rtran", "rtranif0", "rtranif1", "pullup", "pulldown", "alias", "bind", "disable", "fork",
            "join", "join_any", "join_none", "return", "break", "continue", "wait", "force", "release",
            "deassign", "event", "modport", "virtual", "extern", "pure", "covergroup", "endgroup",
            "constraint", "rand", "randc", "let", "checker", "endchecker", "config", "endconfig"
        };
        return kKw.contains(w);
    }

    static bool isParamDeclTypeSkip(const std::string& w) {
        static const std::set<std::string> kSkip{
            "parameter", "localparam", "type", "signed", "unsigned", "bit", "logic", "reg", "wire",
            "integer", "int", "shortint", "longint", "byte", "real", "realtime", "shortreal", "time",
            "string", "var", "const", "static", "automatic"
        };
        return kSkip.contains(w);
    }

    static void parseParamListRange(const std::vector<parser::HdlToken>& tokens,
                                    std::size_t fileIdx, std::size_t start, std::size_t stop,
                                    bool defaultOverridable, bool isAnsiHeader,
                                    std::vector<ParamDeclInfo>& decls,
                                    std::vector<std::string>& overridableOrder) {
        bool curOverridable = defaultOverridable;
        int depth = 0;
        std::size_t i = start;
        while (i < stop) {
            const auto& t = tokens[i].text;
            if (depth == 0 && t == "parameter") {
                curOverridable = defaultOverridable;
                ++i;
                continue;
            }
            if (depth == 0 && t == "localparam") {
                curOverridable = false;
                ++i;
                continue;
            }
            if (depth == 0 && (t == "[" || t == "(")) {
                i = param_detail::afterBalancedTok(tokens, i, t, t == "[" ? "]" : ")");
                continue;
            }
            if (t == "(" || t == "[" || t == "{") { ++depth; ++i; continue; }
            if (t == ")" || t == "]" || t == "}") { if (depth > 0) --depth; ++i; continue; }
            if (depth == 0 && tokens[i].kind == parser::HdlTokenKind::Identifier && !isParamDeclTypeSkip(t)) {
                // Skip package::type or user typedef followed by another identifier
                if (i + 1 < stop && tokens[i + 1].text == "::") {
                    i += 2;
                    continue;
                }
                if (i + 1 < stop && tokens[i + 1].kind == parser::HdlTokenKind::Identifier &&
                    !isParamDeclTypeSkip(tokens[i + 1].text)) {
                    ++i;
                    continue;
                }
                const std::string name = t;
                std::size_t next = i + 1;
                // Skip unpacked array dimensions on parameter name if any
                while (next < stop && tokens[next].text == "[") {
                    next = param_detail::afterBalancedTok(tokens, next, "[", "]");
                }
                if (next < stop && tokens[next].text == "=") {
                    const std::size_t eBegin = next + 1;
                    std::size_t eEnd = eBegin;
                    int ed = 0;
                    while (eEnd < stop) {
                        const auto& et = tokens[eEnd].text;
                        if (ed == 0 && (et == "," || et == ";" || et == ")")) break;
                        if (et == "(" || et == "[" || et == "{") ++ed;
                        else if (et == ")" || et == "]" || et == "}") --ed;
                        ++eEnd;
                    }
                    decls.push_back({name, curOverridable, true, fileIdx, eBegin, eEnd});
                    if (curOverridable) overridableOrder.push_back(name);
                    i = (eEnd < stop && tokens[eEnd].text == ",") ? eEnd + 1 : eEnd;
                    continue;
                }
                if (isAnsiHeader && (next >= stop || tokens[next].text == "," || tokens[next].text == ")")) {
                    // Parameter without default value in ANSI #(...) header still takes a positional slot
                    decls.push_back({name, curOverridable, false, fileIdx, 0, 0});
                    if (curOverridable) overridableOrder.push_back(name);
                    i = (next < stop && tokens[next].text == ",") ? next + 1 : next;
                    continue;
                }
            }
            ++i;
        }
    }

    static std::size_t skipBlockPair(const std::vector<parser::HdlToken>& tokens,
                                     std::size_t pos, std::size_t stop,
                                     std::string_view openKw, std::string_view closeKw) {
        int depth = 0;
        for (std::size_t i = pos; i < stop; ++i) {
            if (tokens[i].text == openKw) ++depth;
            else if (tokens[i].text == closeKw) {
                --depth;
                if (depth <= 0) return i + 1;
            }
        }
        return stop;
    }

    void buildImpl(const std::vector<const std::vector<parser::HdlToken>*>& fileTokens,
                   const std::optional<std::string>& topModule) {
        std::map<std::string, ModuleInfo> modules;
        std::set<std::string> defparamTaintedParams;
        bool hasUnparsedDefparam = false;

        // Pass A0: scan all tokens across all files for defparam statements (including inside modules)
        for (std::size_t fi = 0; fi < fileTokens.size(); ++fi) {
            if (!fileTokens[fi]) continue;
            const auto& tokens = *fileTokens[fi];
            for (std::size_t i = 0; i < tokens.size(); ++i) {
                if (tokens[i].text != "defparam") continue;
                std::size_t semi = i + 1;
                while (semi < tokens.size() && tokens[semi].text != ";") ++semi;
                std::size_t eq = i + 1;
                while (eq < semi && tokens[eq].text != "=") ++eq;
                if (eq > i + 1 && eq < semi &&
                    tokens[eq - 1].kind == parser::HdlTokenKind::Identifier) {
                    defparamTaintedParams.insert(tokens[eq - 1].text);
                } else {
                    hasUnparsedDefparam = true;
                }
                i = semi;
            }
        }

        // Pass A: collect all module declarations across all files
        for (std::size_t fi = 0; fi < fileTokens.size(); ++fi) {
            if (!fileTokens[fi]) continue;
            const auto& tokens = *fileTokens[fi];
            for (std::size_t i = 0; i < tokens.size(); ++i) {
                if (tokens[i].text != "module" && tokens[i].text != "macromodule") continue;
                std::size_t nameIdx = i + 1;
                if (nameIdx < tokens.size() &&
                    (tokens[nameIdx].text == "automatic" || tokens[nameIdx].text == "static")) {
                    ++nameIdx;
                }
                if (nameIdx >= tokens.size() || tokens[nameIdx].kind != parser::HdlTokenKind::Identifier) continue;
                const std::string modName = tokens[nameIdx].text;
                std::size_t mEnd = nameIdx + 1;
                while (mEnd < tokens.size() && tokens[mEnd].text != "endmodule") ++mEnd;

                ModuleInfo info;
                info.name = modName;
                info.fileIdx = fi;
                info.begin = i;
                info.end = mEnd;

                // Scan module header: optional imports, optional #(...), optional (...), then ';'
                std::size_t cursor = nameIdx + 1;
                while (cursor < mEnd && tokens[cursor].text == "import") {
                    while (cursor < mEnd && tokens[cursor].text != ";") ++cursor;
                    if (cursor < mEnd) ++cursor;
                }
                if (cursor + 1 < mEnd && tokens[cursor].text == "#" && tokens[cursor + 1].text == "(") {
                    const std::size_t pOpen = cursor + 1;
                    const std::size_t pClose = param_detail::afterBalancedTok(tokens, pOpen, "(", ")");
                    if (pClose <= mEnd && pClose > pOpen + 1) {
                        info.hasAnsiParamList = true;
                        parseParamListRange(tokens, fi, pOpen + 1, pClose - 1, true, true,
                                            info.decls, info.overridableOrder);
                    }
                    cursor = pClose;
                }
                if (cursor < mEnd && tokens[cursor].text == "(") {
                    cursor = param_detail::afterBalancedTok(tokens, cursor, "(", ")");
                }
                while (cursor < mEnd && tokens[cursor].text != ";") ++cursor;
                info.headerEnd = (cursor < mEnd) ? cursor + 1 : mEnd;

                // Scan module body for body parameter/localparam declarations (skipping function/task/class)
                for (std::size_t k = info.headerEnd; k < mEnd; ++k) {
                    const auto& kw = tokens[k].text;
                    if (kw == "function") { k = skipBlockPair(tokens, k, mEnd, "function", "endfunction") - 1; continue; }
                    if (kw == "task") { k = skipBlockPair(tokens, k, mEnd, "task", "endtask") - 1; continue; }
                    if (kw == "class") { k = skipBlockPair(tokens, k, mEnd, "class", "endclass") - 1; continue; }
                    if (kw == "parameter" || kw == "localparam") {
                        std::size_t semi = k + 1;
                        int d = 0;
                        while (semi < mEnd) {
                            const auto& st = tokens[semi].text;
                            if (d == 0 && st == ";") break;
                            if (st == "(" || st == "[" || st == "{") ++d;
                            else if (st == ")" || st == "]" || st == "}") --d;
                            ++semi;
                        }
                        const bool isOverridable = (kw == "parameter" && !info.hasAnsiParamList);
                        parseParamListRange(tokens, fi, k + 1, semi, isOverridable, false,
                                            info.decls, info.overridableOrder);
                        k = semi;
                    }
                }

                // Keep first definition if duplicate module name appears
                if (!modules.contains(modName)) {
                    modules.emplace(modName, std::move(info));
                }
                i = mEnd;
            }
        }

        if (modules.empty()) return;

        // Pass B: collect instantiations inside each module body (with generate-if guard tracking)
        std::set<std::string> instantiatedAnywhere;
        for (auto& [modName, mod] : modules) {
            const auto& tokens = *fileTokens[mod.fileIdx];
            // Recursive-descent mini-scanner for module body items to track generate-if guards cleanly
            auto skipProceduralStmt = [&](std::size_t pos, std::size_t stop) -> std::size_t {
                if (pos >= stop) return stop;
                int bd = 0;
                int pd = 0;
                bool sawBlock = false;
                for (std::size_t k = pos; k < stop; ++k) {
                    const auto& t = tokens[k].text;
                    if (t == "(") { ++pd; continue; }
                    if (t == ")") { if (pd > 0) --pd; continue; }
                    if (pd > 0) continue;
                    if (t == "begin" || t == "case" || t == "casex" || t == "casez") {
                        ++bd;
                        sawBlock = true;
                        continue;
                    }
                    if (t == "end" || t == "endcase") {
                        if (bd > 0) --bd;
                        if (bd == 0 && sawBlock) return k + 1;
                        continue;
                    }
                    if (t == ";" && bd == 0) return k + 1;
                }
                return stop;
            };

            auto parseOverrideList = [&](std::size_t oOpen, std::size_t oClose,
                                         bool& malformed, std::vector<OverrideArg>& args) {
                std::size_t itemStart = oOpen + 1;
                const std::size_t stop = oClose - 1;
                int d = 0;
                bool sawNamed = false;
                bool sawPositional = false;
                auto flushItem = [&](std::size_t a, std::size_t b) {
                    if (a >= b) return;
                    if (tokens[a].text == "." && a + 2 < b &&
                        tokens[a + 1].kind == parser::HdlTokenKind::Identifier &&
                        tokens[a + 2].text == "(") {
                        const std::size_t valClose = param_detail::afterBalancedTok(tokens, a + 2, "(", ")");
                        if (valClose != b) { malformed = true; return; }
                        sawNamed = true;
                        OverrideArg arg;
                        arg.named = true;
                        arg.formal = tokens[a + 1].text;
                        arg.emptyValue = (a + 3 >= valClose - 1);
                        arg.exprBegin = a + 3;
                        arg.exprEnd = valClose - 1;
                        args.push_back(std::move(arg));
                    } else {
                        sawPositional = true;
                        OverrideArg arg;
                        arg.named = false;
                        arg.exprBegin = a;
                        arg.exprEnd = b;
                        args.push_back(std::move(arg));
                    }
                };
                for (std::size_t k = oOpen + 1; k < stop; ++k) {
                    const auto& t = tokens[k].text;
                    if (t == "(" || t == "[" || t == "{") ++d;
                    else if (t == ")" || t == "]" || t == "}") --d;
                    else if (d == 0 && t == ",") {
                        flushItem(itemStart, k);
                        itemStart = k + 1;
                    }
                }
                flushItem(itemStart, stop);
                if (sawNamed && sawPositional) malformed = true;
            };

            auto scanRegion = [&](auto&& self, std::size_t pos, std::size_t stop,
                                  const std::vector<GenGuard>& guards, int depth) -> std::size_t {
                if (depth > 64) return stop;
                std::size_t k = pos;
                while (k < stop) {
                    const auto& w = tokens[k].text;
                    if (w == "function") { k = skipBlockPair(tokens, k, stop, "function", "endfunction"); continue; }
                    if (w == "task") { k = skipBlockPair(tokens, k, stop, "task", "endtask"); continue; }
                    if (w == "class") { k = skipBlockPair(tokens, k, stop, "class", "endclass"); continue; }
                    if (w == "specify") { k = skipBlockPair(tokens, k, stop, "specify", "endspecify"); continue; }
                    if (w == "property") { k = skipBlockPair(tokens, k, stop, "property", "endproperty"); continue; }
                    if (w == "sequence") { k = skipBlockPair(tokens, k, stop, "sequence", "endsequence"); continue; }
                    if (w == "always" || w == "always_ff" || w == "always_comb" || w == "always_latch" ||
                        w == "initial" || w == "final") {
                        std::size_t body = k + 1;
                        if ((w == "always" || w == "always_ff") && body < stop && tokens[body].text == "@") {
                            ++body;
                            if (body < stop && tokens[body].text == "(")
                                body = param_detail::afterBalancedTok(tokens, body, "(", ")");
                            else if (body < stop && tokens[body].text == "*")
                                ++body;
                        }
                        k = skipProceduralStmt(body, stop);
                        continue;
                    }
                    if (w == "generate" || w == "endgenerate") { ++k; continue; }
                    if (w == "if" && k + 1 < stop && tokens[k + 1].text == "(") {
                        const std::size_t cOpen = k + 1;
                        const std::size_t cClose = param_detail::afterBalancedTok(tokens, cOpen, "(", ")");
                        if (cClose > stop) { k = stop; break; }
                        std::vector<GenGuard> thenGuards = guards;
                        thenGuards.push_back({mod.fileIdx, cOpen + 1, cClose - 1, false});
                        auto scanGenBranch = [&](std::size_t bPos, const std::vector<GenGuard>& bGuards) -> std::size_t {
                            if (bPos >= stop) return stop;
                            if (tokens[bPos].text == "begin") {
                                std::size_t bEnd = skipBlockPair(tokens, bPos, stop, "begin", "end");
                                std::size_t inner = bPos + 1;
                                if (inner + 1 < bEnd && tokens[inner].text == ":") inner += 2; // : block_name
                                self(self, inner, bEnd > 0 ? bEnd - 1 : bEnd, bGuards, depth + 1);
                                return bEnd;
                            }
                            // Single item (nested if or single instantiation ending at ';')
                            if (tokens[bPos].text == "if") {
                                return self(self, bPos, stop, bGuards, depth + 1);
                            }
                            std::size_t semi = bPos;
                            int pd = 0;
                            while (semi < stop) {
                                const auto& st = tokens[semi].text;
                                if (st == "(" || st == "[" || st == "{") ++pd;
                                else if (st == ")" || st == "]" || st == "}") --pd;
                                else if (pd == 0 && st == ";") { ++semi; break; }
                                ++semi;
                            }
                            self(self, bPos, semi, bGuards, depth + 1);
                            return semi;
                        };
                        std::size_t afterThen = scanGenBranch(cClose, thenGuards);
                        if (afterThen < stop && tokens[afterThen].text == "else") {
                            std::vector<GenGuard> elseGuards = guards;
                            elseGuards.push_back({mod.fileIdx, cOpen + 1, cClose - 1, true});
                            k = scanGenBranch(afterThen + 1, elseGuards);
                        } else {
                            k = afterThen;
                        }
                        if (depth > 0) return k; // when called for single-item else-if
                        continue;
                    }
                    // Module instantiation candidate: <targetMod> [#(...)] <instName> [[...]] (...) ;
                    if (tokens[k].kind == parser::HdlTokenKind::Identifier && !isKeywordNotModule(w) &&
                        modules.contains(w)) {
                        std::size_t cur = k + 1;
                        bool hasOvr = false;
                        bool malformed = false;
                        std::vector<OverrideArg> ovrArgs;
                        if (cur + 1 < stop && tokens[cur].text == "#" && tokens[cur + 1].text == "(") {
                            const std::size_t oOpen = cur + 1;
                            const std::size_t oClose = param_detail::afterBalancedTok(tokens, oOpen, "(", ")");
                            if (oClose <= stop) {
                                hasOvr = true;
                                parseOverrideList(oOpen, oClose, malformed, ovrArgs);
                                cur = oClose;
                            }
                        }
                        // One or more comma-separated instances: inst1 (...), inst2 (...);
                        bool matchedInst = false;
                        while (cur < stop && tokens[cur].kind == parser::HdlTokenKind::Identifier &&
                               !isKeywordNotModule(tokens[cur].text)) {
                            std::size_t afterName = cur + 1;
                            while (afterName < stop && tokens[afterName].text == "[") {
                                afterName = param_detail::afterBalancedTok(tokens, afterName, "[", "]");
                            }
                            if (afterName < stop && tokens[afterName].text == "(") {
                                const std::size_t portClose = param_detail::afterBalancedTok(tokens, afterName, "(", ")");
                                if (portClose <= stop) {
                                    matchedInst = true;
                                    InstSite site;
                                    site.target = w;
                                    site.fileIdx = mod.fileIdx;
                                    site.hasOverrides = hasOvr;
                                    site.malformedOverrides = malformed;
                                    site.overrides = ovrArgs;
                                    site.genGuards = guards;
                                    mod.instances.push_back(std::move(site));
                                    instantiatedAnywhere.insert(w);
                                    cur = portClose;
                                    if (cur < stop && tokens[cur].text == ",") { ++cur; continue; }
                                    if (cur < stop && tokens[cur].text == ";") { ++cur; }
                                    break;
                                }
                            }
                            break;
                        }
                        if (matchedInst) {
                            k = cur;
                            continue;
                        }
                    }
                    ++k;
                }
                return k;
            };

            scanRegion(scanRegion, mod.headerEnd, mod.end, {}, 0);
        }

        // Helper: apply defparam taint to an environment for a module
        auto applyDefparamTaint = [&](const ModuleInfo& mod, ResolvedModuleParamEnv& env) {
            if (hasUnparsedDefparam) {
                for (const auto& p : mod.overridableOrder) {
                    env.overrides.erase(p);
                    env.unknownParams.insert(p);
                }
                return;
            }
            for (const auto& p : mod.overridableOrder) {
                if (defparamTaintedParams.contains(p)) {
                    env.overrides.erase(p);
                    env.unknownParams.insert(p);
                }
            }
        };

        // Helper: compute effective params map of a module under an environment
        auto evalEffectiveParams = [&](const ModuleInfo& mod, const ResolvedModuleParamEnv& env) {
            std::map<std::string, std::int64_t> eff;
            for (const auto& d : mod.decls) {
                if (d.overridable) {
                    if (env.unknownParams.contains(d.name)) {
                        eff.erase(d.name);
                    } else if (const auto it = env.overrides.find(d.name); it != env.overrides.end()) {
                        eff[d.name] = it->second;
                    } else if (d.hasDefault) {
                        if (const auto v = param_detail::evalVerilogConstTokens(
                                *fileTokens[d.fileIdx], d.exprBegin, d.exprEnd, &eff)) {
                            eff[d.name] = *v;
                        } else {
                            eff.erase(d.name);
                        }
                    }
                } else {
                    if (d.hasDefault) {
                        if (const auto v = param_detail::evalVerilogConstTokens(
                                *fileTokens[d.fileIdx], d.exprBegin, d.exprEnd, &eff)) {
                            eff[d.name] = *v;
                        } else {
                            eff.erase(d.name);
                        }
                    }
                }
            }
            return eff;
        };

        auto makeAllUnknownEnv = [&](const ModuleInfo& mod) {
            ResolvedModuleParamEnv env;
            for (const auto& p : mod.overridableOrder) env.unknownParams.insert(p);
            return env;
        };

        // Pass C: BFS propagation from roots
        std::vector<std::string> roots;
        if (topModule && modules.contains(*topModule)) {
            roots.push_back(*topModule);
        } else {
            for (const auto& [name, _] : modules) {
                if (!instantiatedAnywhere.contains(name)) roots.push_back(name);
            }
            if (roots.empty()) {
                for (const auto& [name, _] : modules) roots.push_back(name);
            }
        }

        constexpr std::size_t kMaxEnvsPerModule = 64;
        constexpr std::size_t kMaxTotalVisits = 512;
        std::map<std::string, std::set<ResolvedModuleParamEnv>> seenEnvs;
        std::deque<std::pair<std::string, ResolvedModuleParamEnv>> queue;

        auto enqueue = [&](const std::string& name, ResolvedModuleParamEnv env) {
            auto& mod = modules.at(name);
            applyDefparamTaint(mod, env);
            auto& seen = seenEnvs[name];
            if (seen.contains(env)) return;
            if (seen.size() >= kMaxEnvsPerModule) {
                const auto unk = makeAllUnknownEnv(mod);
                if (seen.insert(unk).second) {
                    envsByModule_[name].push_back(unk);
                    queue.emplace_back(name, unk);
                }
                return;
            }
            seen.insert(env);
            envsByModule_[name].push_back(env);
            queue.emplace_back(name, std::move(env));
        };

        for (const auto& r : roots) {
            enqueue(r, ResolvedModuleParamEnv{});
        }

        std::size_t visits = 0;
        bool truncated = false;
        while (!queue.empty()) {
            auto [curName, curEnv] = std::move(queue.front());
            queue.pop_front();
            if (++visits > kMaxTotalVisits) {
                truncated = true;
                break;
            }
            const auto& curMod = modules.at(curName);
            const auto effParams = evalEffectiveParams(curMod, curEnv);

            for (const auto& inst : curMod.instances) {
                const auto targetIt = modules.find(inst.target);
                if (targetIt == modules.end()) continue;
                const auto& targetMod = targetIt->second;

                // Evaluate enclosing generate-if guards in parent's effective parameter environment.
                // Skip ONLY if provably false; unknown guard keeps the instance active!
                bool provablyDead = false;
                for (const auto& g : inst.genGuards) {
                    const auto cv = param_detail::evalVerilogConstTokens(
                        *fileTokens[g.fileIdx], g.condBegin, g.condEnd, &effParams);
                    if (cv) {
                        const bool active = g.negated ? (*cv == 0) : (*cv != 0);
                        if (!active) { provablyDead = true; break; }
                    }
                }
                if (provablyDead) continue;

                ResolvedModuleParamEnv childEnv;
                if (inst.hasOverrides) {
                    if (inst.malformedOverrides) {
                        childEnv = makeAllUnknownEnv(targetMod);
                    } else {
                        std::size_t posIdx = 0;
                        for (const auto& arg : inst.overrides) {
                            std::string formalName;
                            if (arg.named) {
                                formalName = arg.formal;
                                if (arg.emptyValue) continue; // .P() -> uses target default
                            } else {
                                if (posIdx >= targetMod.overridableOrder.size()) {
                                    childEnv = makeAllUnknownEnv(targetMod);
                                    break;
                                }
                                formalName = targetMod.overridableOrder[posIdx++];
                            }
                            const auto val = param_detail::evalVerilogConstTokens(
                                *fileTokens[inst.fileIdx], arg.exprBegin, arg.exprEnd, &effParams);
                            if (val) {
                                childEnv.overrides[formalName] = *val;
                            } else {
                                childEnv.unknownParams.insert(formalName);
                            }
                        }
                    }
                }
                enqueue(inst.target, std::move(childEnv));
            }
        }

        if (truncated) {
            // Conservatively ensure any remaining reachable modules cannot falsely prune
            for (const auto& [name, mod] : modules) {
                if (instantiatedAnywhere.contains(name)) {
                    const auto unk = makeAllUnknownEnv(mod);
                    if (seenEnvs[name].insert(unk).second) {
                        envsByModule_[name].push_back(unk);
                    }
                }
            }
        }

        // If an explicit --top-module was specified, mark modules that ARE instantiated in the project
        // (e.g. only under a provably-dead generate branch or another unused top) as unreachable from top
        // if BFS from topModule never reached them.
        if (topModule && modules.contains(*topModule)) {
            for (const auto& [name, _] : modules) {
                if (!seenEnvs.contains(name) && instantiatedAnywhere.contains(name)) {
                    unreachableModules_.insert(name);
                }
            }
        }
    }
};

} // namespace fpga::analysis::detail
