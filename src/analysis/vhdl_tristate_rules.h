#pragma once

#include "analysis/analyzer.h"
#include "parser/design_parser.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fpga::analysis::detail {

namespace vhdl_tri_detail {

inline std::string lowerAscii(std::string_view text) {
    std::string out(text);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

inline std::size_t afterBalancedParen(const std::vector<parser::HdlToken>& tokens,
                                      std::size_t open, std::size_t stop) {
    if (open >= stop || tokens[open].text != "(") return open;
    int depth = 0;
    for (std::size_t i = open; i < stop; ++i) {
        if (tokens[i].text == "(") ++depth;
        else if (tokens[i].text == ")") {
            --depth;
            if (depth == 0) return i + 1;
        }
    }
    return stop;
}

// Recognize ALL VHDL high-Z literals:
// - character literal 'Z' / 'z'
// - binary vector string literal containing Z/z ("ZZZZ", "10ZZ", "01_ZZ")
// - VHDL bit-string literal with adjacent base specifier (b/o/x, optional u/s, optional length prefix):
//   b"10ZZ", ub"01ZZ", 8b"0000_ZZZZ", o"7Z", x"FZ", 12x"ZZZ", sx"0Z", etc.
inline bool isVhdlHighZLiteral(const std::vector<parser::HdlToken>& tokens, std::size_t index) {
    const auto& tok = tokens[index];
    if (tok.kind != parser::HdlTokenKind::Number && tok.kind != parser::HdlTokenKind::String) {
        return false;
    }
    const std::string text = lowerAscii(tok.text);
    if (text.size() < 3) return false;

    // 1. Character literal 'Z' / 'z'
    if (text.front() == '\'' && text.back() == '\'') {
        return text.size() == 3 && text[1] == 'z';
    }

    // 2. Double-quoted vector literal or bit-string literal
    if (text.front() != '"' || text.back() != '"') return false;
    const std::string_view inner(text.data() + 1, text.size() - 2);
    if (inner.find('z') == std::string_view::npos) return false;

    // Determine bit-string base specifier if an immediately adjacent prefix token precedes '"'
    char base = 'b'; // plain "..." is binary std_logic_vector literal
    if (index > 0) {
        const auto& prev = tokens[index - 1];
        if ((prev.kind == parser::HdlTokenKind::Identifier ||
             prev.kind == parser::HdlTokenKind::Number) &&
            prev.offset + prev.text.size() == tok.offset) {
            const std::string p = lowerAscii(prev.text);
            // Parse optional decimal length prefix, optional 'u'/'s', and base char 'b'/'o'/'x'/'d'
            std::size_t pos = 0;
            while (pos < p.size() && std::isdigit(static_cast<unsigned char>(p[pos]))) ++pos;
            if (pos < p.size() && (p[pos] == 'u' || p[pos] == 's')) ++pos;
            if (pos + 1 == p.size()) {
                const char b = p[pos];
                if (b == 'b' || b == 'o' || b == 'x') {
                    base = b;
                } else if (b == 'd') {
                    return false; // decimal bit-string literal cannot represent Z
                }
            }
        }
    }

    std::string_view allowed;
    if (base == 'b') allowed = "01xzuhwl-_";
    else if (base == 'o') allowed = "01234567xzuhwl-_";
    else allowed = "0123456789abcdefxzuhwl-_";

    for (char c : inner) {
        if (allowed.find(c) == std::string_view::npos) return false;
    }
    return true;
}

inline bool isVhdlComparisonOp(std::string_view op) {
    return op == "=" || op == "/=" || op == "?=" || op == "?/=" ||
           op == "<" || op == "<=" || op == ">" || op == ">=" ||
           op == "?<" || op == "?<=" || op == "?>" || op == "?>=";
}

// Check if token at `zIdx` (or its immediately enclosing parenthesized aggregate/expression)
// is directly an operand of a comparison operator (e.g. `sig = 'Z'`, `'Z' = sig`,
// `lane = (others => 'Z')`, `sig /= "ZZZZ"`, `sig ?= 'Z'`, `sig ?/= 'Z'`).
inline bool isComparisonOperand(const std::vector<parser::HdlToken>& tokens,
                                std::size_t zIdx, std::size_t rhsBegin, std::size_t rhsEnd) {
    // Expand `lo..hi` to cover any adjacent bit-string base prefix (e.g. `x"ZZ"`)
    std::size_t lo = zIdx;
    std::size_t hi = zIdx + 1;
    if (lo > rhsBegin && tokens[lo].kind == parser::HdlTokenKind::String &&
        (tokens[lo - 1].kind == parser::HdlTokenKind::Identifier ||
         tokens[lo - 1].kind == parser::HdlTokenKind::Number) &&
        tokens[lo - 1].offset + tokens[lo - 1].text.size() == tokens[lo].offset) {
        --lo;
    }

    // Check immediate neighbors, and also walk out through enclosing parens `(others => 'Z')`
    // or `( 'Z' )` so `lane = (others => 'Z')` and `(others => 'Z') /= lane` are recognized!
    for (int climb = 0; climb < 8; ++climb) {
        if (lo > rhsBegin) {
            const auto& prev = tokens[lo - 1].text;
            if (isVhdlComparisonOp(prev)) return true;
            // Handle VHDL-2008 `?` + `/=` or `?` + `=` split tokens if any
            if (lo >= rhsBegin + 2 && tokens[lo - 2].text == "?" &&
                (prev == "/=" || prev == "=" || prev == "<" || prev == "<=" || prev == ">" || prev == ">=")) {
                return true;
            }
        }
        if (hi < rhsEnd) {
            const auto& next = tokens[hi].text;
            if (isVhdlComparisonOp(next)) return true;
            if (next == "?" && hi + 1 < rhsEnd &&
                (tokens[hi + 1].text == "/=" || tokens[hi + 1].text == "=" ||
                 tokens[hi + 1].text == "<" || tokens[hi + 1].text == "<=" ||
                 tokens[hi + 1].text == ">" || tokens[hi + 1].text == ">=")) {
                return true;
            }
        }
        // Climb to the enclosing `(...)` pair if one wraps `lo..hi` inside `rhsBegin..rhsEnd`
        std::size_t openParen = rhsEnd;
        int d = 0;
        for (std::size_t k = lo; k > rhsBegin; --k) {
            const auto& t = tokens[k - 1].text;
            if (t == ")") ++d;
            else if (t == "(") {
                if (d == 0) { openParen = k - 1; break; }
                --d;
            }
        }
        if (openParen >= rhsEnd) break;
        const std::size_t closeParen = afterBalancedParen(tokens, openParen, rhsEnd);
        if (closeParen <= hi || closeParen > rhsEnd) break;
        // Stop climbing if the enclosing paren is a function call like `to_stdlogic(...)`
        // unless we already checked the inner comparison `sig = 'Z'` above!
        if (openParen > rhsBegin &&
            tokens[openParen - 1].kind == parser::HdlTokenKind::Identifier &&
            lowerAscii(tokens[openParen - 1].text) != "others") {
            break;
        }
        lo = openParen;
        hi = closeParen;
    }
    return false;
}

inline bool isStatementStartKeywordNotAssign(std::string_view w) {
    return w == "if" || w == "elsif" || w == "while" || w == "for" || w == "loop" ||
           w == "case" || w == "when" || w == "assert" || w == "report" || w == "wait" ||
           w == "return" || w == "exit" || w == "next" || w == "null" || w == "end" ||
           w == "attribute" || w == "alias" || w == "type" || w == "subtype" ||
           w == "constant" || w == "signal" || w == "variable" || w == "shared" ||
           w == "file" || w == "component" || w == "use" || w == "library" ||
           w == "entity" || w == "architecture" || w == "package" || w == "configuration" ||
           w == "function" || w == "procedure" || w == "process" || w == "block" ||
           w == "generate" || w == "generic" || w == "port";
}

// Extract all base target identifiers from a VHDL assignment LHS `[lhsBegin .. lhsEnd)`.
// Handles: `sig`, `sig(3)`, `sig(11 downto 0)`, `rec.field(0)`, and VHDL-2008 aggregates `(a, b(0))`.
inline void extractVhdlLhsTargets(const std::vector<parser::HdlToken>& tokens,
                                  std::size_t lhsBegin, std::size_t lhsEnd,
                                  std::vector<std::pair<std::string, std::string>>& outTargets) {
    if (lhsBegin >= lhsEnd) return;
    // Aggregate LHS: `(t1, t2, ...)`
    if (tokens[lhsBegin].text == "(" &&
        afterBalancedParen(tokens, lhsBegin, lhsEnd) == lhsEnd) {
        std::size_t itemStart = lhsBegin + 1;
        int d = 0;
        for (std::size_t i = lhsBegin + 1; i + 1 < lhsEnd; ++i) {
            const auto& t = tokens[i].text;
            if (t == "(") ++d;
            else if (t == ")") --d;
            else if (d == 0 && t == ",") {
                extractVhdlLhsTargets(tokens, itemStart, i, outTargets);
                itemStart = i + 1;
            }
        }
        extractVhdlLhsTargets(tokens, itemStart, lhsEnd - 1, outTargets);
        return;
    }
    // Named aggregate item `idx => target` inside LHS aggregate
    {
        int d = 0;
        for (std::size_t i = lhsBegin; i < lhsEnd; ++i) {
            if (tokens[i].text == "(") ++d;
            else if (tokens[i].text == ")") --d;
            else if (d == 0 && tokens[i].text == "=>") {
                extractVhdlLhsTargets(tokens, i + 1, lhsEnd, outTargets);
                return;
            }
        }
    }
    if (tokens[lhsBegin].kind != parser::HdlTokenKind::Identifier) return;
    const std::string lowerName = lowerAscii(tokens[lhsBegin].text);
    if (isStatementStartKeywordNotAssign(lowerName)) return;
    // Validate the rest of LHS is only indexing `(...)` and/or record field `.ident`
    std::size_t k = lhsBegin + 1;
    while (k < lhsEnd) {
        if (tokens[k].text == "(") {
            const std::size_t next = afterBalancedParen(tokens, k, lhsEnd);
            if (next <= k) return;
            k = next;
        } else if (tokens[k].text == "." && k + 1 < lhsEnd &&
                   tokens[k + 1].kind == parser::HdlTokenKind::Identifier) {
            k += 2;
        } else {
            return; // Not a clean assignment target (e.g. contains relational/arithmetic ops)
        }
    }
    outTargets.emplace_back(lowerName, tokens[lhsBegin].text);
}

} // namespace vhdl_tri_detail

struct VhdlTriStateEntityInfo {
    std::string lowerName;
    std::filesystem::path file;
    std::set<std::string> allPorts;
    std::set<std::string> outOrInoutPorts;
    std::set<std::string> generics;
    bool structureTopLevel{true};
};

class VhdlTriStateProjectContext {
public:
    static VhdlTriStateProjectContext build(
        const std::vector<parser::DesignUnitInfo>& structure,
        const std::vector<const std::vector<parser::HdlToken>*>& vhdlFileTokens,
        const AnalysisOptions& options) {
        VhdlTriStateProjectContext ctx;
        ctx.buildImpl(structure, vhdlFileTokens, options);
        return ctx;
    }

    [[nodiscard]] const VhdlTriStateEntityInfo* findEntity(
        const std::string& lowerEntityName,
        const std::filesystem::path& preferFile) const {
        // Prefer same-file entity if duplicate names exist; otherwise resolve cross-file!
        const VhdlTriStateEntityInfo* fallback = nullptr;
        const auto normFile = preferFile.lexically_normal();
        for (const auto& ent : entities_) {
            if (ent.lowerName != lowerEntityName) continue;
            if (ent.file.lexically_normal() == normFile) return &ent;
            if (!fallback) fallback = &ent;
        }
        return fallback;
    }

    [[nodiscard]] bool isTopBoundaryEntity(const std::string& lowerEntityName) const {
        return topBoundaryEntities_.contains(lowerEntityName);
    }

private:
    std::vector<VhdlTriStateEntityInfo> entities_;
    std::set<std::string> topBoundaryEntities_;

    void buildImpl(const std::vector<parser::DesignUnitInfo>& structure,
                   const std::vector<const std::vector<parser::HdlToken>*>& vhdlFileTokens,
                   const AnalysisOptions& options) {
        std::set<std::string> knownEntities;
        for (const auto& unit : structure) {
            if (unit.kind != parser::DesignUnitKind::VhdlEntity) continue;
            VhdlTriStateEntityInfo info;
            info.lowerName = vhdl_tri_detail::lowerAscii(unit.name);
            info.file = unit.location.file;
            info.structureTopLevel = unit.topLevel;
            for (const auto& port : unit.ports) {
                const auto pn = vhdl_tri_detail::lowerAscii(port.name);
                info.allPorts.insert(pn);
                if (port.direction == parser::PortDirection::Output ||
                    port.direction == parser::PortDirection::Inout) {
                    info.outOrInoutPorts.insert(pn);
                }
            }
            for (const auto& g : unit.parameters) {
                info.generics.insert(vhdl_tri_detail::lowerAscii(g.name));
            }
            knownEntities.insert(info.lowerName);
            entities_.push_back(std::move(info));
        }

        // Cross-file VHDL architecture instantiation scan:
        // handles split entity/architecture files in ANY order!
        std::set<std::string> instantiatedEntities;
        for (const auto& unit : structure) {
            if (unit.kind != parser::DesignUnitKind::VhdlEntity) continue;
            for (const auto& inst : unit.instances) {
                instantiatedEntities.insert(vhdl_tri_detail::lowerAscii(inst.target));
            }
        }
        for (const auto* tokPtr : vhdlFileTokens) {
            if (!tokPtr) continue;
            const auto& tokens = *tokPtr;
            for (std::size_t i = 0; i + 4 < tokens.size(); ++i) {
                if (vhdl_tri_detail::lowerAscii(tokens[i].text) != "architecture" ||
                    vhdl_tri_detail::lowerAscii(tokens[i + 2].text) != "of" ||
                    tokens[i + 3].kind != parser::HdlTokenKind::Identifier) {
                    continue;
                }
                const std::string archName = vhdl_tri_detail::lowerAscii(tokens[i + 1].text);
                // Advance to architecture `begin`
                std::size_t body = i + 4;
                while (body < tokens.size() &&
                       vhdl_tri_detail::lowerAscii(tokens[body].text) != "begin") {
                    ++body;
                }
                if (body >= tokens.size()) break;
                // Find matching `end [architecture] [archName];`
                std::size_t archEnd = body + 1;
                int nestedBlock = 0;
                while (archEnd < tokens.size()) {
                    const auto w = vhdl_tri_detail::lowerAscii(tokens[archEnd].text);
                    if (w == "architecture" && archEnd + 2 < tokens.size() &&
                        vhdl_tri_detail::lowerAscii(tokens[archEnd + 2].text) == "of") {
                        break;
                    }
                    if (w == "process" || w == "case" || w == "if" || w == "loop" || w == "generate" || w == "block") {
                        if (archEnd == 0 || vhdl_tri_detail::lowerAscii(tokens[archEnd - 1].text) != "end") {
                            if (w == "process" || w == "block") ++nestedBlock;
                        }
                    } else if (w == "end") {
                        const auto next = (archEnd + 1 < tokens.size())
                            ? vhdl_tri_detail::lowerAscii(tokens[archEnd + 1].text)
                            : std::string{};
                        if (next == "process" || next == "block") {
                            if (nestedBlock > 0) --nestedBlock;
                        } else if (nestedBlock == 0 &&
                                   (next == "architecture" || next == archName || next == ";")) {
                            break;
                        }
                    }
                    ++archEnd;
                }

                // Scan concurrent region of architecture body for instantiations:
                //   <label> : entity <lib>.<ent> [(<arch>)] [generic map (...)] port map (...)
                //   <label> : [component] <comp> [generic map (...)] port map (...)
                bool inProcess = false;
                for (std::size_t k = body + 1; k + 2 < archEnd; ++k) {
                    const auto w = vhdl_tri_detail::lowerAscii(tokens[k].text);
                    if (w == "process" && (k == 0 || vhdl_tri_detail::lowerAscii(tokens[k - 1].text) != "end")) {
                        inProcess = true;
                        continue;
                    }
                    if (w == "end" && k + 1 < archEnd && vhdl_tri_detail::lowerAscii(tokens[k + 1].text) == "process") {
                        inProcess = false;
                        ++k;
                        continue;
                    }
                    if (inProcess) continue;
                    if (tokens[k].text != ":" || k == 0 ||
                        tokens[k - 1].kind != parser::HdlTokenKind::Identifier) {
                        continue;
                    }
                    std::size_t targetIdx = k + 1;
                    if (targetIdx >= archEnd) continue;
                    const auto kw = vhdl_tri_detail::lowerAscii(tokens[targetIdx].text);
                    std::string targetEntity;
                    if (kw == "entity") {
                        ++targetIdx;
                        // Skip optional `lib.` prefix
                        if (targetIdx + 2 < archEnd && tokens[targetIdx + 1].text == ".") {
                            targetIdx += 2;
                        }
                        if (targetIdx < archEnd && tokens[targetIdx].kind == parser::HdlTokenKind::Identifier) {
                            targetEntity = vhdl_tri_detail::lowerAscii(tokens[targetIdx].text);
                        }
                    } else {
                        if (kw == "component") ++targetIdx;
                        if (targetIdx < archEnd && tokens[targetIdx].kind == parser::HdlTokenKind::Identifier) {
                            const auto cand = vhdl_tri_detail::lowerAscii(tokens[targetIdx].text);
                            if (knownEntities.contains(cand)) {
                                // Confirm `port map` or `generic map` follows before `;`
                                bool hasMap = false;
                                for (std::size_t scan = targetIdx + 1; scan + 1 < archEnd; ++scan) {
                                    if (tokens[scan].text == ";") break;
                                    const auto sw = vhdl_tri_detail::lowerAscii(tokens[scan].text);
                                    const auto sw2 = vhdl_tri_detail::lowerAscii(tokens[scan + 1].text);
                                    if ((sw == "port" || sw == "generic") && sw2 == "map") {
                                        hasMap = true;
                                        break;
                                    }
                                }
                                if (hasMap) targetEntity = cand;
                            }
                        }
                    }
                    if (!targetEntity.empty()) {
                        instantiatedEntities.insert(targetEntity);
                    }
                }
                i = archEnd;
            }
        }

        // Compute top-level boundary entity set
        if (options.topModule) {
            topBoundaryEntities_.insert(vhdl_tri_detail::lowerAscii(*options.topModule));
        } else {
            for (const auto& ent : entities_) {
                if (ent.structureTopLevel && !instantiatedEntities.contains(ent.lowerName)) {
                    topBoundaryEntities_.insert(ent.lowerName);
                }
            }
        }
    }
};

template <typename EmitFn>
inline void checkVhdlInternalTriState(
    const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens,
    const std::vector<parser::DesignUnitInfo>& structure,
    const AnalysisOptions& options,
    const VhdlTriStateProjectContext* projectCtx,
    EmitFn&& emitViolation) {
    using namespace vhdl_tri_detail;

    std::optional<VhdlTriStateProjectContext> localCtx;
    const VhdlTriStateProjectContext* ctx = projectCtx;
    if (!ctx) {
        const std::vector<const std::vector<parser::HdlToken>*> single{&tokens};
        localCtx = VhdlTriStateProjectContext::build(structure, single, options);
        ctx = &*localCtx;
    }

    struct ArchScope {
        std::size_t begin{0};
        std::size_t bodyBegin{0};
        std::size_t end{0};
        std::string entityLower;
        std::set<std::string> knownTargets;
        std::set<std::string> boundaryExemptPorts;
        bool isTopBoundary{false};
    };

    std::vector<ArchScope> scopes;
    for (std::size_t i = 0; i + 3 < tokens.size(); ++i) {
        if (lowerAscii(tokens[i].text) != "architecture" ||
            lowerAscii(tokens[i + 2].text) != "of" ||
            tokens[i + 3].kind != parser::HdlTokenKind::Identifier) {
            continue;
        }
        if (!scopes.empty()) scopes.back().end = i;
        ArchScope sc;
        sc.begin = i;
        sc.end = tokens.size();
        sc.entityLower = lowerAscii(tokens[i + 3].text);
        if (const auto* ent = ctx->findEntity(sc.entityLower, source.path())) {
            sc.isTopBoundary = ctx->isTopBoundaryEntity(sc.entityLower);
            sc.knownTargets.insert(ent->allPorts.begin(), ent->allPorts.end());
            if (sc.isTopBoundary) {
                sc.boundaryExemptPorts = ent->outOrInoutPorts;
            }
        }
        // Find architecture `begin`
        std::size_t b = i + 4;
        while (b < tokens.size() && lowerAscii(tokens[b].text) != "begin") ++b;
        sc.bodyBegin = b;
        scopes.push_back(std::move(sc));
    }

    for (auto& sc : scopes) {
        if (sc.bodyBegin >= sc.end) continue;

        // Collect all `signal` and `variable` declarations inside this architecture
        // (architecture declarative part, block/generate declarative parts, and process declarative parts).
        // Explicitly do NOT collect `constant` or `generic` as mutable assignment targets!
        for (std::size_t k = sc.begin; k < sc.end; ++k) {
            const auto kw = lowerAscii(tokens[k].text);
            if (kw != "signal" && kw != "variable") continue;
            // Skip parameter list `signal`/`variable` inside function/procedure headers if needed?
            // Actually inside procedure/process, `variable` and `signal` are internal targets too.
            std::size_t cur = k + 1;
            std::vector<std::string> declared;
            while (cur < sc.end && tokens[cur].kind == parser::HdlTokenKind::Identifier) {
                declared.push_back(lowerAscii(tokens[cur++].text));
                if (cur >= sc.end || tokens[cur].text != ",") break;
                ++cur;
            }
            if (cur < sc.end && tokens[cur].text == ":") {
                sc.knownTargets.insert(declared.begin(), declared.end());
            }
        }

        // Analyze a single executable statement `[stmtBegin .. stmtEnd)` (not including trailing ';')
        auto inspectStatement = [&](std::size_t stmtBegin, std::size_t stmtEnd, bool insideProcess) {
            while (stmtBegin < stmtEnd && tokens[stmtBegin].text == ";") ++stmtBegin;
            if (stmtBegin >= stmtEnd) return;

            // Strip optional leading statement label `<label> :`
            if (stmtBegin + 2 < stmtEnd &&
                tokens[stmtBegin].kind == parser::HdlTokenKind::Identifier &&
                tokens[stmtBegin + 1].text == ":") {
                stmtBegin += 2;
            }
            if (stmtBegin >= stmtEnd) return;

            // Check for VHDL selected signal assignment: `with <sel> select <target> <= ...`
            bool isSelectedAssign = false;
            const auto firstKw = lowerAscii(tokens[stmtBegin].text);
            if (firstKw == "with") {
                int pd = 0;
                std::size_t selPos = stmtEnd;
                for (std::size_t k = stmtBegin + 1; k < stmtEnd; ++k) {
                    if (tokens[k].text == "(") ++pd;
                    else if (tokens[k].text == ")") --pd;
                    else if (pd == 0 && lowerAscii(tokens[k].text) == "select") {
                        selPos = k;
                        break;
                    }
                }
                if (selPos >= stmtEnd) return;
                stmtBegin = selPos + 1;
                isSelectedAssign = true;
                if (stmtBegin >= stmtEnd) return;
            } else if (isStatementStartKeywordNotAssign(firstKw)) {
                return;
            }

            // Locate the assignment operator (`<=`, or `:=` inside process) at paren depth 0
            std::size_t assignOp = stmtEnd;
            {
                int pd = 0;
                for (std::size_t k = stmtBegin; k < stmtEnd; ++k) {
                    const auto& t = tokens[k].text;
                    if (t == "(") ++pd;
                    else if (t == ")") --pd;
                    else if (pd == 0 && (t == "<=" || (insideProcess && t == ":="))) {
                        assignOp = k;
                        break;
                    }
                }
            }
            if (assignOp >= stmtEnd || assignOp == stmtBegin) return;

            // Extract LHS targets
            std::vector<std::pair<std::string, std::string>> lhsTargets;
            extractVhdlLhsTargets(tokens, stmtBegin, assignOp, lhsTargets);
            if (lhsTargets.empty()) return;

            // Filter LHS targets against hierarchy & scope:
            // keep targets that are known internal signals/variables OR non-top entity ports;
            // exempt ONLY top-level boundary `out`/`inout` ports!
            std::vector<std::pair<std::string, std::string>> activeInternalTargets;
            for (const auto& [low, disp] : lhsTargets) {
                if (!sc.knownTargets.contains(low)) continue;
                if (sc.isTopBoundary && sc.boundaryExemptPorts.contains(low)) continue;
                activeInternalTargets.emplace_back(low, disp);
            }
            if (activeInternalTargets.empty()) return;

            // Scan RHS `[assignOp + 1 .. stmtEnd)` separating value arms from `when` conditions/choices
            const std::size_t rhsBegin = assignOp + 1;
            bool inWhenClause = false;
            int pd = 0;
            std::size_t armIndex = 0;
            std::set<std::pair<std::size_t, std::string>> reportedArmTarget;

            for (std::size_t k = rhsBegin; k < stmtEnd; ++k) {
                const auto& t = tokens[k].text;
                const auto low = lowerAscii(t);
                if (t == "(") { ++pd; continue; }
                if (t == ")") { if (pd > 0) --pd; continue; }
                if (pd == 0) {
                    if (low == "when") {
                        inWhenClause = true;
                        continue;
                    }
                    if (!isSelectedAssign && low == "else") {
                        inWhenClause = false;
                        ++armIndex;
                        continue;
                    }
                    if (isSelectedAssign && t == ",") {
                        inWhenClause = false;
                        ++armIndex;
                        continue;
                    }
                }
                if (inWhenClause) continue;

                // Skip delay specification `after <expr>` if any
                if (pd == 0 && low == "after") {
                    // Nothing after `after` in this waveform arm is a value until `else`/`,`
                    inWhenClause = true;
                    continue;
                }

                if (!isVhdlHighZLiteral(tokens, k)) continue;
                if (isComparisonOperand(tokens, k, rhsBegin, stmtEnd)) continue;

                for (const auto& [lowTgt, dispTgt] : activeInternalTargets) {
                    if (reportedArmTarget.insert({armIndex, lowTgt}).second) {
                        emitViolation(tokens[k].line, tokens[k].column,
                                      "内部层次目标的赋值表达式含三态 Z：" + dispTgt);
                    }
                }
            }
        };

        // Forward statement splitter across architecture body `[sc.bodyBegin + 1 .. sc.end)`
        // Handles nested `process (...) [decls] begin ... end process;`, `block [decls] begin ... end block;`,
        // `generate [decls] begin ... end generate;`, `if ... then ... elsif ... then ... else ... end if;`,
        // `case ... is when ... => ... end case;`, `loop ... end loop;`, and concurrent statements!
        bool inProcessDecl = false;
        bool inProcessBody = false;
        bool inSubprog = false;
        int subprogDepth = 0;
        std::size_t stmtStart = sc.bodyBegin + 1;
        int pd = 0;

        for (std::size_t k = sc.bodyBegin + 1; k < sc.end; ++k) {
            const auto& t = tokens[k].text;
            const auto low = lowerAscii(t);

            if (t == "(") { ++pd; continue; }
            if (t == ")") { if (pd > 0) --pd; continue; }
            if (pd != 0) continue;

            // Skip nested function/procedure bodies inside architecture/process declarations
            if ((low == "function" || low == "procedure") &&
                (k == 0 || lowerAscii(tokens[k - 1].text) != "end")) {
                inSubprog = true;
                ++subprogDepth;
                continue;
            }
            if (inSubprog) {
                if (low == "end" && k + 1 < sc.end) {
                    const auto nx = lowerAscii(tokens[k + 1].text);
                    if (nx == "function" || nx == "procedure") {
                        --subprogDepth;
                        if (subprogDepth <= 0) { inSubprog = false; subprogDepth = 0; }
                        while (k < sc.end && tokens[k].text != ";") ++k;
                        stmtStart = k + 1;
                    }
                }
                continue;
            }

            // Track process declarative region vs process executable body
            if (low == "process" && (k == 0 || lowerAscii(tokens[k - 1].text) != "end")) {
                inProcessDecl = true;
                inProcessBody = false;
                // Skip optional sensitivity list `(...)`
                if (k + 1 < sc.end && tokens[k + 1].text == "(") {
                    k = afterBalancedParen(tokens, k + 1, sc.end) - 1;
                }
                stmtStart = k + 1;
                continue;
            }
            if (inProcessDecl) {
                if (low == "begin") {
                    inProcessDecl = false;
                    inProcessBody = true;
                    stmtStart = k + 1;
                }
                continue;
            }
            if (inProcessBody && low == "end" && k + 1 < sc.end &&
                lowerAscii(tokens[k + 1].text) == "process") {
                inProcessBody = false;
                while (k < sc.end && tokens[k].text != ";") ++k;
                stmtStart = k + 1;
                continue;
            }

            // Statement delimiters at paren depth 0:
            // - `;` ends any statement (concurrent or sequential)
            // - `begin` starts inner block/generate body
            // - `generate` (not preceded by `end`) starts VHDL-93 generate body without `begin`
            // - `then`, `loop`, `=>` (at pd==0, i.e. `case when ... =>`, NEVER inside aggregate `(...)`!)
            // - `else` ONLY inside a process when `else` begins the statement (`stmtStart == k`, i.e. `if ...; else ...`),
            //   so VHDL-2008 conditional signal assignments `x <= a when c else b;` inside processes stay intact!
            if (t == ";") {
                inspectStatement(stmtStart, k, inProcessBody);
                stmtStart = k + 1;
            } else if (low == "begin" || low == "then" || low == "loop" || t == "=>") {
                stmtStart = k + 1;
            } else if (low == "generate" && (k == 0 || lowerAscii(tokens[k - 1].text) != "end")) {
                stmtStart = k + 1;
            } else if (inProcessBody && low == "else" && stmtStart == k) {
                stmtStart = k + 1;
            }
        }
    }
}

} // namespace fpga::analysis::detail
