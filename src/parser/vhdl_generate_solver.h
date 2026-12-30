#pragma once

#include "core/source.h"
#include "parser/design_parser.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fpga::parser::vhdl_gen {

inline constexpr std::int64_t kDefaultIntMin = -2147483648LL;
inline constexpr std::int64_t kDefaultIntMax = 2147483647LL;
inline constexpr std::int64_t kWideIntMin = -(1LL << 50);
inline constexpr std::int64_t kWideIntMax = (1LL << 50);

// Exact two's-complement 128-bit signed integer fallback for toolchains without
// native __int128 (e.g., MSVC x64). Non-MSVC compilers (GCC/Clang) keep native
// __int128 unchanged unless FPGA_FORCE_PORTABLE_INT128 is explicitly defined
// for cross-implementation equivalence testing.
struct PortableInt128 {
    std::uint64_t lo{0};
    std::int64_t hi{0};

    constexpr PortableInt128() noexcept = default;
    constexpr PortableInt128(std::int64_t v) noexcept
        : lo(static_cast<std::uint64_t>(v)), hi(v < 0 ? -1 : 0) {}
    constexpr PortableInt128(std::uint64_t low, std::int64_t high) noexcept
        : lo(low), hi(high) {}

    explicit constexpr operator std::int64_t() const noexcept {
        return static_cast<std::int64_t>(lo);
    }

    constexpr PortableInt128 operator+() const noexcept { return *this; }

    constexpr PortableInt128 operator-() const noexcept {
        const std::uint64_t nLo = ~lo + 1ULL;
        const std::uint64_t carry = (nLo == 0ULL) ? 1ULL : 0ULL;
        const std::uint64_t nHi = ~static_cast<std::uint64_t>(hi) + carry;
        return PortableInt128(nLo, static_cast<std::int64_t>(nHi));
    }

    friend constexpr PortableInt128 operator+(PortableInt128 a, PortableInt128 b) noexcept {
        const std::uint64_t sumLo = a.lo + b.lo;
        const std::uint64_t carry = (sumLo < a.lo) ? 1ULL : 0ULL;
        const std::uint64_t sumHi = static_cast<std::uint64_t>(a.hi) +
                                    static_cast<std::uint64_t>(b.hi) + carry;
        return PortableInt128(sumLo, static_cast<std::int64_t>(sumHi));
    }

    friend constexpr PortableInt128 operator-(PortableInt128 a, PortableInt128 b) noexcept {
        const std::uint64_t diffLo = a.lo - b.lo;
        const std::uint64_t borrow = (a.lo < b.lo) ? 1ULL : 0ULL;
        const std::uint64_t diffHi = static_cast<std::uint64_t>(a.hi) -
                                     static_cast<std::uint64_t>(b.hi) - borrow;
        return PortableInt128(diffLo, static_cast<std::int64_t>(diffHi));
    }

    friend constexpr PortableInt128 operator*(PortableInt128 a, PortableInt128 b) noexcept {
        // Two's-complement 128-bit product modulo 2^128 equals unsigned 128x128 low 128 bits.
        const std::uint64_t a0 = a.lo & 0xFFFFFFFFULL;
        const std::uint64_t a1 = a.lo >> 32;
        const std::uint64_t b0 = b.lo & 0xFFFFFFFFULL;
        const std::uint64_t b1 = b.lo >> 32;

        const std::uint64_t p00 = a0 * b0;
        const std::uint64_t p01 = a0 * b1;
        const std::uint64_t p10 = a1 * b0;
        const std::uint64_t p11 = a1 * b1;

        const std::uint64_t mid = (p00 >> 32) + (p01 & 0xFFFFFFFFULL) + (p10 & 0xFFFFFFFFULL);
        const std::uint64_t prodLo = (p00 & 0xFFFFFFFFULL) | (mid << 32);
        const std::uint64_t prodHi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);

        const std::uint64_t hiU = prodHi +
                                  a.lo * static_cast<std::uint64_t>(b.hi) +
                                  static_cast<std::uint64_t>(a.hi) * b.lo;
        return PortableInt128(prodLo, static_cast<std::int64_t>(hiU));
    }

    constexpr PortableInt128& operator+=(PortableInt128 rhs) noexcept {
        *this = *this + rhs;
        return *this;
    }

    constexpr PortableInt128& operator-=(PortableInt128 rhs) noexcept {
        *this = *this - rhs;
        return *this;
    }

    constexpr PortableInt128& operator*=(PortableInt128 rhs) noexcept {
        *this = *this * rhs;
        return *this;
    }

    friend constexpr bool operator==(PortableInt128 a, PortableInt128 b) noexcept {
        return a.hi == b.hi && a.lo == b.lo;
    }

    friend constexpr bool operator!=(PortableInt128 a, PortableInt128 b) noexcept {
        return !(a == b);
    }

    friend constexpr bool operator<(PortableInt128 a, PortableInt128 b) noexcept {
        return (a.hi < b.hi) || (a.hi == b.hi && a.lo < b.lo);
    }

    friend constexpr bool operator<=(PortableInt128 a, PortableInt128 b) noexcept {
        return !(b < a);
    }

    friend constexpr bool operator>(PortableInt128 a, PortableInt128 b) noexcept {
        return b < a;
    }

    friend constexpr bool operator>=(PortableInt128 a, PortableInt128 b) noexcept {
        return !(a < b);
    }
};

#if defined(__SIZEOF_INT128__) && !defined(FPGA_FORCE_PORTABLE_INT128)
using SolverInt128 = __int128;
#else
using SolverInt128 = PortableInt128;
#endif

inline std::string toLower(std::string_view value) {
    std::string out(value.size(), '\0');
    for (std::size_t i = 0; i < value.size(); ++i) {
        out[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(value[i])));
    }
    return out;
}

inline bool iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

inline std::int64_t floorDiv(std::int64_t a, std::int64_t b) {
    // Requires b > 0
    std::int64_t q = a / b;
    std::int64_t r = a % b;
    if (r != 0 && a < 0) --q;
    return q;
}

inline std::int64_t ceilDiv(std::int64_t a, std::int64_t b) {
    // Requires b > 0
    std::int64_t q = a / b;
    std::int64_t r = a % b;
    if (r != 0 && a > 0) ++q;
    return q;
}

inline std::optional<std::int64_t> parseDecimalDigits(std::string_view raw, int base = 10) {
    if (raw.empty()) return std::nullopt;
    SolverInt128 acc = 0;
    bool anyDigit = false;
    for (char ch : raw) {
        if (ch == '_') continue;
        int digit = -1;
        if (ch >= '0' && ch <= '9') digit = ch - '0';
        else if (ch >= 'a' && ch <= 'f') digit = 10 + (ch - 'a');
        else if (ch >= 'A' && ch <= 'F') digit = 10 + (ch - 'A');
        else return std::nullopt;
        if (digit < 0 || digit >= base) return std::nullopt;
        anyDigit = true;
        acc = acc * base + digit;
        if (acc > static_cast<SolverInt128>(std::numeric_limits<std::int64_t>::max())) {
            return std::nullopt;
        }
    }
    if (!anyDigit) return std::nullopt;
    return static_cast<std::int64_t>(acc);
}

enum class NormKind {
    Ident,
    IntLit,
    RealLit,
    BoolLit,
    CharLit,
    StrLit,
    Op,
    LParen,
    RParen,
    Other
};

struct NormTok {
    NormKind kind{NormKind::Other};
    std::string text;
    std::int64_t intVal{0};
    bool boolVal{false};
};

inline bool tokensAdjacent(const HdlToken& a, const HdlToken& b) {
    return b.offset == a.offset + a.text.size();
}

inline bool isVhdlKeywordOp(std::string_view low) {
    return low == "and" || low == "or" || low == "xor" || low == "nand" ||
           low == "nor" || low == "xnor" || low == "not" || low == "mod" ||
           low == "rem" || low == "abs" || low == "to" || low == "downto" ||
           low == "others";
}

inline std::vector<NormTok> normalizeExprTokens(const std::vector<HdlToken>& tokens,
                                                std::size_t begin,
                                                std::size_t end) {
    std::vector<NormTok> out;
    out.reserve(end > begin ? end - begin : 0);
    for (std::size_t i = begin; i < end; ++i) {
        const auto& tok = tokens[i];
        // VHDL character literals:
        // Case 1: "'" + "0'" (lexer merges digit + trailing single quote into Number)
        if (tok.text == "'" && i + 1 < end &&
            tokensAdjacent(tok, tokens[i + 1]) &&
            tokens[i + 1].text.size() == 2 && tokens[i + 1].text[1] == '\'') {
            std::string lit = "'";
            lit.push_back(tokens[i + 1].text[0]);
            lit.push_back('\'');
            out.push_back(NormTok{NormKind::CharLit, std::move(lit), 0, false});
            ++i;
            continue;
        }
        // Case 2: "'" + single-char token + "'" (e.g. 'Z', 'a', '-')
        if (tok.text == "'" && i + 2 < end &&
            tokensAdjacent(tok, tokens[i + 1]) &&
            tokensAdjacent(tokens[i + 1], tokens[i + 2]) &&
            tokens[i + 1].text.size() == 1 &&
            tokens[i + 2].text == "'") {
            std::string lit = "'";
            lit.push_back(tokens[i + 1].text[0]);
            lit.push_back('\'');
            out.push_back(NormTok{NormKind::CharLit, std::move(lit), 0, false});
            i += 2;
            continue;
        }

        // Two-character VHDL operators split into adjacent single-char symbol tokens
        if (i + 1 < end && tokensAdjacent(tok, tokens[i + 1])) {
            const auto& a = tok.text;
            const auto& b = tokens[i + 1].text;
            if ((a == "<" && b == "=") || (a == ">" && b == "=") ||
                (a == "/" && b == "=") || (a == "=" && b == ">") ||
                (a == ":" && b == "=") || (a == "*" && b == "*")) {
                out.push_back(NormTok{NormKind::Op, a + b, 0, false});
                ++i;
                continue;
            }
        }

        // VHDL based integer literal: <base>#<digits># (e.g. 16#FF#, 2#1010#)
        if (tok.kind == HdlTokenKind::Number && i + 3 < end &&
            tokens[i + 1].text == "#" && tokens[i + 3].text == "#" &&
            tokensAdjacent(tok, tokens[i + 1]) &&
            tokensAdjacent(tokens[i + 1], tokens[i + 2]) &&
            tokensAdjacent(tokens[i + 2], tokens[i + 3])) {
            const auto base = parseDecimalDigits(tok.text, 10);
            if (base && *base >= 2 && *base <= 16) {
                if (const auto val = parseDecimalDigits(tokens[i + 2].text, static_cast<int>(*base))) {
                    out.push_back(NormTok{NormKind::IntLit, std::to_string(*val), *val, false});
                    i += 3;
                    continue;
                }
            }
        }

        if (tok.text == "(") {
            out.push_back(NormTok{NormKind::LParen, "(", 0, false});
            continue;
        }
        if (tok.text == ")") {
            out.push_back(NormTok{NormKind::RParen, ")", 0, false});
            continue;
        }
        if (tok.kind == HdlTokenKind::Number) {
            if (tok.text.find('.') != std::string::npos) {
                out.push_back(NormTok{NormKind::RealLit, toLower(tok.text), 0, false});
            } else if (const auto val = parseDecimalDigits(tok.text, 10)) {
                out.push_back(NormTok{NormKind::IntLit, std::to_string(*val), *val, false});
            } else {
                out.push_back(NormTok{NormKind::Other, toLower(tok.text), 0, false});
            }
            continue;
        }
        if (tok.kind == HdlTokenKind::String) {
            out.push_back(NormTok{NormKind::StrLit, tok.text, 0, false});
            continue;
        }
        if (tok.kind == HdlTokenKind::Identifier) {
            const auto low = toLower(tok.text);
            if (low == "true") {
                out.push_back(NormTok{NormKind::BoolLit, "true", 0, true});
            } else if (low == "false") {
                out.push_back(NormTok{NormKind::BoolLit, "false", 0, false});
            } else if (isVhdlKeywordOp(low)) {
                out.push_back(NormTok{NormKind::Op, low, 0, false});
            } else {
                out.push_back(NormTok{NormKind::Ident, low, 0, false});
            }
            continue;
        }
        if (tok.text == "=" || tok.text == "/=" || tok.text == "<" || tok.text == "<=" ||
            tok.text == ">" || tok.text == ">=" || tok.text == "+" || tok.text == "-" ||
            tok.text == "*" || tok.text == "/" || tok.text == "**" || tok.text == "&" ||
            tok.text == "|" || tok.text == "," || tok.text == "." || tok.text == "=>" ||
            tok.text == ":=") {
            out.push_back(NormTok{NormKind::Op, tok.text, 0, false});
            continue;
        }
        out.push_back(NormTok{NormKind::Other, toLower(tok.text), 0, false});
    }
    return out;
}

struct IntRange {
    std::int64_t lo{kDefaultIntMin};
    std::int64_t hi{kDefaultIntMax};
    bool isEmpty() const { return lo > hi; }
};

enum class VarKind {
    Integer,
    Boolean,
    Bit,
    Enum,
    Real,
    Symbolic
};

struct VarInfo {
    VarKind kind{VarKind::Symbolic};
    std::optional<IntRange> intRange;
    std::optional<std::string> enumType;
};

struct LinExpr {
    std::map<std::string, std::int64_t> coeffs;
    std::int64_t constant{0};

    bool isConst() const { return coeffs.empty(); }

    static LinExpr fromConst(std::int64_t c) {
        LinExpr e;
        e.constant = c;
        return e;
    }

    static LinExpr fromVar(std::string name, std::int64_t coeff = 1) {
        LinExpr e;
        if (coeff != 0) e.coeffs[std::move(name)] = coeff;
        return e;
    }

    static std::optional<LinExpr> add(const LinExpr& a, const LinExpr& b, std::int64_t signB = 1) {
        LinExpr out = a;
        const SolverInt128 c = static_cast<SolverInt128>(out.constant) +
                           static_cast<SolverInt128>(signB) * static_cast<SolverInt128>(b.constant);
        if (c < std::numeric_limits<std::int64_t>::min() / 4 ||
            c > std::numeric_limits<std::int64_t>::max() / 4) {
            return std::nullopt;
        }
        out.constant = static_cast<std::int64_t>(c);
        for (const auto& [v, k] : b.coeffs) {
            const SolverInt128 nv = static_cast<SolverInt128>(out.coeffs[v]) +
                                static_cast<SolverInt128>(signB) * static_cast<SolverInt128>(k);
            if (nv < std::numeric_limits<std::int64_t>::min() / 4 ||
                nv > std::numeric_limits<std::int64_t>::max() / 4) {
                return std::nullopt;
            }
            if (nv == 0) out.coeffs.erase(v);
            else out.coeffs[v] = static_cast<std::int64_t>(nv);
        }
        return out;
    }

    static std::optional<LinExpr> scale(const LinExpr& a, std::int64_t factor) {
        if (factor == 0) return LinExpr::fromConst(0);
        LinExpr out;
        const SolverInt128 c = static_cast<SolverInt128>(a.constant) * static_cast<SolverInt128>(factor);
        if (c < std::numeric_limits<std::int64_t>::min() / 4 ||
            c > std::numeric_limits<std::int64_t>::max() / 4) {
            return std::nullopt;
        }
        out.constant = static_cast<std::int64_t>(c);
        for (const auto& [v, k] : a.coeffs) {
            const SolverInt128 nv = static_cast<SolverInt128>(k) * static_cast<SolverInt128>(factor);
            if (nv < std::numeric_limits<std::int64_t>::min() / 4 ||
                nv > std::numeric_limits<std::int64_t>::max() / 4) {
                return std::nullopt;
            }
            if (nv != 0) out.coeffs[v] = static_cast<std::int64_t>(nv);
        }
        return out;
    }

    std::string canonical() const {
        std::string s;
        for (const auto& [v, k] : coeffs) {
            if (!s.empty()) s.push_back('+');
            s += std::to_string(k) + "*" + v;
        }
        if (!s.empty()) s.push_back('+');
        s += std::to_string(constant);
        return s;
    }
};

struct DimRange {
    bool descending{true}; // true = downto, false = to
    std::optional<LinExpr> left;
    std::optional<LinExpr> right;
};

enum class NlOp {
    Mul,
    Div,
    Mod,
    Rem,
    Pow,
    Abs,
    Uninterp
};

struct NlDef {
    NlOp op{NlOp::Mul};
    std::string tag; // non-empty for Uninterp
    std::vector<LinExpr> args;
    std::optional<IntRange> intRange;
};

inline std::string makeNlVarName(NlOp op,
                                 const std::string& tag,
                                 std::vector<LinExpr> args) {
    if (op == NlOp::Mul && args.size() == 2 &&
        args[0].canonical() > args[1].canonical()) {
        std::swap(args[0], args[1]);
    }
    std::string s = "$nl(";
    switch (op) {
    case NlOp::Mul: s += "mul"; break;
    case NlOp::Div: s += "div"; break;
    case NlOp::Mod: s += "mod"; break;
    case NlOp::Rem: s += "rem"; break;
    case NlOp::Pow: s += "pow"; break;
    case NlOp::Abs: s += "abs"; break;
    case NlOp::Uninterp: s += "uf:" + tag; break;
    }
    for (const auto& a : args) {
        s.push_back(',');
        s += a.canonical();
    }
    s.push_back(')');
    return s;
}

inline std::optional<std::int64_t> evalNlConcrete(NlOp op,
                                                  const std::vector<std::int64_t>& vals) {
    constexpr SolverInt128 kLimMin = std::numeric_limits<std::int64_t>::min() / 4;
    constexpr SolverInt128 kLimMax = std::numeric_limits<std::int64_t>::max() / 4;
    switch (op) {
    case NlOp::Mul: {
        if (vals.size() != 2) return std::nullopt;
        const SolverInt128 r = static_cast<SolverInt128>(vals[0]) * static_cast<SolverInt128>(vals[1]);
        if (r < kLimMin || r > kLimMax) return std::nullopt;
        return static_cast<std::int64_t>(r);
    }
    case NlOp::Div: {
        if (vals.size() != 2 || vals[1] == 0) return std::nullopt;
        if (vals[0] == std::numeric_limits<std::int64_t>::min() && vals[1] == -1) return std::nullopt;
        return vals[0] / vals[1];
    }
    case NlOp::Rem: {
        if (vals.size() != 2 || vals[1] == 0) return std::nullopt;
        if (vals[0] == std::numeric_limits<std::int64_t>::min() && vals[1] == -1) return 0;
        return vals[0] % vals[1];
    }
    case NlOp::Mod: {
        if (vals.size() != 2 || vals[1] == 0) return std::nullopt;
        if (vals[0] == std::numeric_limits<std::int64_t>::min() && vals[1] == -1) return 0;
        auto r = vals[0] % vals[1];
        if (r != 0 && ((r < 0) != (vals[1] < 0))) r += vals[1];
        return r;
    }
    case NlOp::Pow: {
        if (vals.size() != 2 || vals[1] < 0 || vals[1] > 48) return std::nullopt;
        SolverInt128 acc = 1;
        SolverInt128 base = vals[0];
        for (std::int64_t p = 0; p < vals[1]; ++p) {
            acc *= base;
            if (acc < kLimMin || acc > kLimMax) return std::nullopt;
        }
        return static_cast<std::int64_t>(acc);
    }
    case NlOp::Abs: {
        if (vals.size() != 1 || vals[0] == std::numeric_limits<std::int64_t>::min()) return std::nullopt;
        return vals[0] < 0 ? -vals[0] : vals[0];
    }
    case NlOp::Uninterp:
        return std::nullopt;
    }
    return std::nullopt;
}

struct LocalTypedIntVar {
    std::string scopedName;
    IntRange range;
    std::vector<std::string> enclosingLoopVars;
};

struct VhdlEnv {
    std::map<std::string, VarInfo> vars;
    std::map<std::string, std::int64_t> constInts;
    std::map<std::string, bool> constBools;
    std::map<std::string, std::string> constLits;
    std::map<std::string, std::vector<NormTok>> aliasExprs;
    std::map<std::string, IntRange> intSubtypes;
    std::map<std::string, std::vector<std::string>> enumTypes;
    std::set<std::string> enumLiterals;
    std::set<std::string> declaredSignals;
    std::map<std::string, std::vector<DimRange>> objectDims;
    std::map<std::string, std::vector<DimRange>> arrayTypes;
    std::map<std::string, std::string> unconstrainedArrayElem;
    std::shared_ptr<std::map<std::string, NlDef>> nlDefs{
        std::make_shared<std::map<std::string, NlDef>>()};

    std::string registerNl(NlDef def) const {
        if (def.op == NlOp::Mul && def.args.size() == 2 &&
            def.args[0].canonical() > def.args[1].canonical()) {
            std::swap(def.args[0], def.args[1]);
        }
        const auto name = makeNlVarName(def.op, def.tag, def.args);
        if (nlDefs) {
            nlDefs->try_emplace(name, std::move(def));
        }
        return name;
    }
};

enum class RelOp { Eq, Ne, Lt, Le, Gt, Ge };

inline RelOp invertRelOp(RelOp op) {
    switch (op) {
    case RelOp::Eq: return RelOp::Ne;
    case RelOp::Ne: return RelOp::Eq;
    case RelOp::Lt: return RelOp::Ge;
    case RelOp::Le: return RelOp::Gt;
    case RelOp::Gt: return RelOp::Le;
    case RelOp::Ge: return RelOp::Lt;
    }
    return RelOp::Eq;
}

inline RelOp flipRelOp(RelOp op) {
    switch (op) {
    case RelOp::Eq: return RelOp::Eq;
    case RelOp::Ne: return RelOp::Ne;
    case RelOp::Lt: return RelOp::Gt;
    case RelOp::Le: return RelOp::Ge;
    case RelOp::Gt: return RelOp::Lt;
    case RelOp::Ge: return RelOp::Le;
    }
    return RelOp::Eq;
}

struct CondNode;
using CondPtr = std::shared_ptr<const CondNode>;

struct ExprVal {
    std::optional<LinExpr> lin;
    std::optional<bool> boolConst;
    CondPtr boolFormula;
    bool isIntTyped{false};
    bool isBoolTyped{false};
    bool isRealTyped{false};
    bool isKnownLiteral{false};
    std::optional<std::string> varName; // if direct reference to a declared var
    std::string canonical;
};

struct CondNode {
    enum class Kind {
        BoolConst,
        BoolVar,
        Rel,
        Not,
        And,
        Or,
        Xor,
        Opaque
    } kind{Kind::Opaque};

    bool constVal{false};
    std::string text;
    RelOp relOp{RelOp::Eq};
    ExprVal lhs;
    ExprVal rhs;
    std::vector<CondPtr> children;

    static CondPtr makeConst(bool v) {
        auto n = std::make_shared<CondNode>();
        n->kind = Kind::BoolConst;
        n->constVal = v;
        return n;
    }

    static CondPtr makeBoolVar(std::string name) {
        auto n = std::make_shared<CondNode>();
        n->kind = Kind::BoolVar;
        n->text = std::move(name);
        return n;
    }

    static CondPtr makeOpaque(std::string canon) {
        auto n = std::make_shared<CondNode>();
        n->kind = Kind::Opaque;
        n->text = std::move(canon);
        return n;
    }

    static CondPtr makeRel(RelOp op, ExprVal l, ExprVal r) {
        auto n = std::make_shared<CondNode>();
        n->kind = Kind::Rel;
        n->relOp = op;
        n->lhs = std::move(l);
        n->rhs = std::move(r);
        return n;
    }

    static CondPtr makeNot(CondPtr c) {
        if (!c) return nullptr;
        auto n = std::make_shared<CondNode>();
        n->kind = Kind::Not;
        n->children.push_back(std::move(c));
        return n;
    }

    static CondPtr makeAnd(std::vector<CondPtr> ch) {
        std::vector<CondPtr> flat;
        for (auto& c : ch) {
            if (!c) continue;
            if (c->kind == Kind::BoolConst) {
                if (!c->constVal) return makeConst(false);
                continue;
            }
            if (c->kind == Kind::And) {
                for (const auto& sub : c->children) flat.push_back(sub);
            } else {
                flat.push_back(std::move(c));
            }
        }
        if (flat.empty()) return makeConst(true);
        if (flat.size() == 1) return flat.front();
        auto n = std::make_shared<CondNode>();
        n->kind = Kind::And;
        n->children = std::move(flat);
        return n;
    }

    static CondPtr makeOr(std::vector<CondPtr> ch) {
        std::vector<CondPtr> flat;
        for (auto& c : ch) {
            if (!c) continue;
            if (c->kind == Kind::BoolConst) {
                if (c->constVal) return makeConst(true);
                continue;
            }
            if (c->kind == Kind::Or) {
                for (const auto& sub : c->children) flat.push_back(sub);
            } else {
                flat.push_back(std::move(c));
            }
        }
        if (flat.empty()) return makeConst(false);
        if (flat.size() == 1) return flat.front();
        auto n = std::make_shared<CondNode>();
        n->kind = Kind::Or;
        n->children = std::move(flat);
        return n;
    }

    static CondPtr makeXor(CondPtr a, CondPtr b) {
        auto n = std::make_shared<CondNode>();
        n->kind = Kind::Xor;
        n->children = {std::move(a), std::move(b)};
        return n;
    }
};

struct ScopeLookup {
    const VhdlEnv& env;
    // Active for-generate loop variables: raw lowercase name -> scoped var name ("i@frameId")
    std::map<std::string, std::string> loopVarMap;
    // Active local constants from enclosing generate/block frames
    std::map<std::string, std::vector<NormTok>> localConstExprs;
    // Active local typed opaque integer constants from enclosing generate/block frames
    std::map<std::string, LocalTypedIntVar> localTypedIntVars;
    // Active local object dimension ranges, array subtypes, and integer subtypes
    std::map<std::string, std::vector<DimRange>> localObjectDims;
    std::map<std::string, std::vector<DimRange>> localArrayTypes;
    std::map<std::string, std::string> localUnconstrainedArrayElem;
    std::map<std::string, IntRange> localIntSubtypes;
    int aliasDepth{0};

    const std::vector<DimRange>* findObjectDims(const std::string& name) const {
        if (const auto it = localObjectDims.find(name); it != localObjectDims.end()) {
            return &it->second;
        }
        if (const auto it = env.objectDims.find(name); it != env.objectDims.end()) {
            return &it->second;
        }
        if (const auto it = localArrayTypes.find(name); it != localArrayTypes.end()) {
            return &it->second;
        }
        if (const auto it = env.arrayTypes.find(name); it != env.arrayTypes.end()) {
            return &it->second;
        }
        return nullptr;
    }

    const std::vector<DimRange>* findArrayType(const std::string& name) const {
        if (const auto it = localArrayTypes.find(name); it != localArrayTypes.end()) {
            return &it->second;
        }
        if (const auto it = env.arrayTypes.find(name); it != env.arrayTypes.end()) {
            return &it->second;
        }
        return nullptr;
    }

    std::optional<std::string> findUnconstrainedElem(const std::string& name) const {
        if (const auto it = localUnconstrainedArrayElem.find(name);
            it != localUnconstrainedArrayElem.end()) {
            return it->second;
        }
        if (const auto it = env.unconstrainedArrayElem.find(name);
            it != env.unconstrainedArrayElem.end()) {
            return it->second;
        }
        return std::nullopt;
    }

    std::optional<IntRange> findIntSubtype(const std::string& name) const {
        if (const auto it = localIntSubtypes.find(name); it != localIntSubtypes.end()) {
            return it->second;
        }
        if (const auto it = env.intSubtypes.find(name); it != env.intSubtypes.end()) {
            return it->second;
        }
        return std::nullopt;
    }
};

class ExprParser {
public:
    ExprParser(const std::vector<NormTok>& toks, const ScopeLookup& scope)
        : toks_(toks), scope_(scope) {}

    CondPtr parseCondition() {
        if (toks_.empty()) return nullptr;
        pos_ = 0;
        auto expr = parseLogical();
        if (pos_ != toks_.size()) {
            return CondNode::makeOpaque(joinRange(0, toks_.size()));
        }
        return toCond(expr);
    }

    ExprVal parseValueExpr() {
        if (toks_.empty()) return ExprVal{};
        pos_ = 0;
        auto expr = parseLogical();
        if (pos_ != toks_.size()) {
            ExprVal fallback;
            fallback.canonical = joinRange(0, toks_.size());
            return fallback;
        }
        return expr;
    }

private:
    const std::vector<NormTok>& toks_;
    const ScopeLookup& scope_;
    std::size_t pos_{0};

    std::string joinRange(std::size_t a, std::size_t b) const {
        std::string s;
        for (std::size_t k = a; k < b && k < toks_.size(); ++k) {
            if (!s.empty()) s.push_back(' ');
            s += toks_[k].text;
        }
        return s;
    }

    bool atEnd() const { return pos_ >= toks_.size(); }
    const NormTok& peek() const { return toks_[pos_]; }

    bool matchOp(std::string_view op) {
        if (!atEnd() && toks_[pos_].kind == NormKind::Op && toks_[pos_].text == op) {
            ++pos_;
            return true;
        }
        return false;
    }

    CondPtr toCond(const ExprVal& v) const {
        if (v.boolFormula) return v.boolFormula;
        if (v.boolConst) return CondNode::makeConst(*v.boolConst);
        if (v.isBoolTyped && v.varName) return CondNode::makeBoolVar(*v.varName);
        if (!v.canonical.empty()) {
            if (v.canonical == "true") return CondNode::makeConst(true);
            if (v.canonical == "false") return CondNode::makeConst(false);
            return CondNode::makeOpaque(v.canonical);
        }
        return CondNode::makeOpaque("?");
    }

    // Precedence: or/nor -> xor/xnor -> and/nand -> relation -> add/sub -> mul/div/mod/rem -> unary -> primary
    ExprVal parseLogical() {
        return parseOr();
    }

    ExprVal parseOr() {
        auto lhs = parseXor();
        while (!atEnd() && peek().kind == NormKind::Op &&
               (peek().text == "or" || peek().text == "nor")) {
            const bool isNor = peek().text == "nor";
            ++pos_;
            auto rhs = parseXor();
            auto c = CondNode::makeOr({toCond(lhs), toCond(rhs)});
            if (isNor) c = CondNode::makeNot(std::move(c));
            ExprVal res;
            res.isBoolTyped = true;
            res.boolFormula = std::move(c);
            res.canonical = "(" + lhs.canonical + (isNor ? " nor " : " or ") + rhs.canonical + ")";
            lhs = std::move(res);
        }
        return lhs;
    }

    ExprVal parseXor() {
        auto lhs = parseAnd();
        while (!atEnd() && peek().kind == NormKind::Op &&
               (peek().text == "xor" || peek().text == "xnor")) {
            const bool isXnor = peek().text == "xnor";
            ++pos_;
            auto rhs = parseAnd();
            auto c = CondNode::makeXor(toCond(lhs), toCond(rhs));
            if (isXnor) c = CondNode::makeNot(std::move(c));
            ExprVal res;
            res.isBoolTyped = true;
            res.boolFormula = std::move(c);
            res.canonical = "(" + lhs.canonical + (isXnor ? " xnor " : " xor ") + rhs.canonical + ")";
            lhs = std::move(res);
        }
        return lhs;
    }

    ExprVal parseAnd() {
        auto lhs = parseRelation();
        while (!atEnd() && peek().kind == NormKind::Op &&
               (peek().text == "and" || peek().text == "nand")) {
            const bool isNand = peek().text == "nand";
            ++pos_;
            auto rhs = parseRelation();
            auto c = CondNode::makeAnd({toCond(lhs), toCond(rhs)});
            if (isNand) c = CondNode::makeNot(std::move(c));
            ExprVal res;
            res.isBoolTyped = true;
            res.boolFormula = std::move(c);
            res.canonical = "(" + lhs.canonical + (isNand ? " nand " : " and ") + rhs.canonical + ")";
            lhs = std::move(res);
        }
        return lhs;
    }

    ExprVal parseRelation() {
        auto lhs = parseAddSub();
        if (!atEnd() && peek().kind == NormKind::Op) {
            std::optional<RelOp> op;
            const auto& t = peek().text;
            if (t == "=") op = RelOp::Eq;
            else if (t == "/=") op = RelOp::Ne;
            else if (t == "<") op = RelOp::Lt;
            else if (t == "<=") op = RelOp::Le;
            else if (t == ">") op = RelOp::Gt;
            else if (t == ">=") op = RelOp::Ge;
            if (op) {
                const std::string opText = t;
                ++pos_;
                auto rhs = parseAddSub();
                // Propagate integer typing across relational comparison if one side is
                // integer-typed and the other is an undeclared symbolic identifier
                // (not known real/bool/char/str/enum).
                auto promoteToIntIfCompat = [&](ExprVal& candidate, const ExprVal& peer) {
                    if (peer.isIntTyped && !candidate.isIntTyped && !candidate.isRealTyped &&
                        !candidate.isBoolTyped && !candidate.isKnownLiteral &&
                        candidate.varName && !candidate.lin) {
                        candidate.isIntTyped = true;
                        candidate.lin = LinExpr::fromVar(*candidate.varName);
                    }
                };
                promoteToIntIfCompat(lhs, rhs);
                promoteToIntIfCompat(rhs, lhs);

                ExprVal res;
                res.isBoolTyped = true;
                res.boolFormula = CondNode::makeRel(*op, lhs, rhs);
                res.canonical = "(" + lhs.canonical + " " + opText + " " + rhs.canonical + ")";
                return res;
            }
        }
        return lhs;
    }

    ExprVal parseAddSub() {
        auto promoteIntArith = [](ExprVal& v) {
            if (!v.lin && !v.isRealTyped && !v.isBoolTyped && !v.isKnownLiteral && v.varName) {
                v.isIntTyped = true;
                v.lin = LinExpr::fromVar(*v.varName);
            }
        };
        auto lhs = parseMulDiv();
        while (!atEnd() && peek().kind == NormKind::Op &&
               (peek().text == "+" || peek().text == "-" || peek().text == "&")) {
            const std::string op = peek().text;
            ++pos_;
            auto rhs = parseMulDiv();
            ExprVal res;
            res.canonical = "(" + lhs.canonical + " " + op + " " + rhs.canonical + ")";
            if (op == "+" || op == "-") {
                if (lhs.isRealTyped || rhs.isRealTyped) {
                    res.isRealTyped = true;
                } else {
                    promoteIntArith(lhs);
                    promoteIntArith(rhs);
                    res.isIntTyped = true;
                    if (lhs.lin && rhs.lin) {
                        res.lin = LinExpr::add(*lhs.lin, *rhs.lin, op == "+" ? 1 : -1);
                        if (res.lin) res.canonical = res.lin->canonical();
                    }
                }
            }
            lhs = std::move(res);
        }
        return lhs;
    }

    ExprVal parseMulDiv() {
        auto promoteIntArith = [](ExprVal& v) {
            if (!v.lin && !v.isRealTyped && !v.isBoolTyped && !v.isKnownLiteral && v.varName) {
                v.isIntTyped = true;
                v.lin = LinExpr::fromVar(*v.varName);
            }
        };
        auto lhs = parseUnary();
        while (!atEnd() && peek().kind == NormKind::Op &&
               (peek().text == "*" || peek().text == "/" ||
                peek().text == "mod" || peek().text == "rem" || peek().text == "**")) {
            const std::string op = peek().text;
            ++pos_;
            auto rhs = parseUnary();
            ExprVal res;
            res.canonical = "(" + lhs.canonical + " " + op + " " + rhs.canonical + ")";
            if (lhs.isRealTyped || rhs.isRealTyped) {
                res.isRealTyped = true;
            } else {
                promoteIntArith(lhs);
                promoteIntArith(rhs);
                res.isIntTyped = true;
                if (lhs.lin && rhs.lin) {
                    if (op == "*") {
                        if (lhs.lin->isConst()) {
                            res.lin = LinExpr::scale(*rhs.lin, lhs.lin->constant);
                        } else if (rhs.lin->isConst()) {
                            res.lin = LinExpr::scale(*lhs.lin, rhs.lin->constant);
                        } else {
                            const auto nl = scope_.env.registerNl(
                                NlDef{NlOp::Mul, "", {*lhs.lin, *rhs.lin}, std::nullopt});
                            res.lin = LinExpr::fromVar(nl);
                        }
                    } else if (op == "/") {
                        if (lhs.lin->isConst() && rhs.lin->isConst() && rhs.lin->constant != 0) {
                            res.lin = LinExpr::fromConst(lhs.lin->constant / rhs.lin->constant);
                        } else {
                            const auto nl = scope_.env.registerNl(
                                NlDef{NlOp::Div, "", {*lhs.lin, *rhs.lin}, std::nullopt});
                            res.lin = LinExpr::fromVar(nl);
                        }
                    } else if (op == "rem") {
                        if (lhs.lin->isConst() && rhs.lin->isConst() && rhs.lin->constant != 0) {
                            res.lin = LinExpr::fromConst(lhs.lin->constant % rhs.lin->constant);
                        } else {
                            const auto nl = scope_.env.registerNl(
                                NlDef{NlOp::Rem, "", {*lhs.lin, *rhs.lin}, std::nullopt});
                            res.lin = LinExpr::fromVar(nl);
                        }
                    } else if (op == "mod") {
                        if (lhs.lin->isConst() && rhs.lin->isConst() && rhs.lin->constant != 0) {
                            const auto a = lhs.lin->constant;
                            const auto b = rhs.lin->constant;
                            auto r = a % b;
                            if (r != 0 && ((r < 0) != (b < 0))) r += b;
                            res.lin = LinExpr::fromConst(r);
                        } else {
                            const auto nl = scope_.env.registerNl(
                                NlDef{NlOp::Mod, "", {*lhs.lin, *rhs.lin}, std::nullopt});
                            res.lin = LinExpr::fromVar(nl);
                        }
                    } else if (op == "**") {
                        bool folded = false;
                        if (lhs.lin->isConst() && rhs.lin->isConst() &&
                            rhs.lin->constant >= 0 && rhs.lin->constant <= 30) {
                            SolverInt128 acc = 1;
                            SolverInt128 base = lhs.lin->constant;
                            bool ok = true;
                            for (std::int64_t p = 0; p < rhs.lin->constant; ++p) {
                                acc *= base;
                                if (acc < std::numeric_limits<std::int64_t>::min() / 4 ||
                                    acc > std::numeric_limits<std::int64_t>::max() / 4) {
                                    ok = false;
                                    break;
                                }
                            }
                            if (ok) {
                                res.lin = LinExpr::fromConst(static_cast<std::int64_t>(acc));
                                folded = true;
                            }
                        }
                        if (!folded) {
                            const auto nl = scope_.env.registerNl(
                                NlDef{NlOp::Pow, "", {*lhs.lin, *rhs.lin}, std::nullopt});
                            res.lin = LinExpr::fromVar(nl);
                        }
                    }
                    if (res.lin) res.canonical = res.lin->canonical();
                }
            }
            lhs = std::move(res);
        }
        return lhs;
    }

    ExprVal parseUnary() {
        if (matchOp("not")) {
            auto sub = parseUnary();
            ExprVal res;
            res.isBoolTyped = true;
            res.boolFormula = CondNode::makeNot(toCond(sub));
            res.canonical = "(not " + sub.canonical + ")";
            return res;
        }
        if (matchOp("+")) {
            return parseUnary();
        }
        if (matchOp("-")) {
            auto sub = parseUnary();
            ExprVal res;
            res.canonical = "(-" + sub.canonical + ")";
            if (sub.isRealTyped) {
                res.isRealTyped = true;
            } else {
                res.isIntTyped = true;
                if (sub.lin) {
                    res.lin = LinExpr::scale(*sub.lin, -1);
                    if (res.lin) res.canonical = res.lin->canonical();
                }
            }
            return res;
        }
        if (matchOp("abs")) {
            auto sub = parseUnary();
            ExprVal res;
            res.isIntTyped = sub.isIntTyped;
            res.isRealTyped = sub.isRealTyped;
            res.canonical = "(abs " + sub.canonical + ")";
            if (sub.lin && !sub.isRealTyped) {
                res.isIntTyped = true;
                if (sub.lin->isConst() &&
                    sub.lin->constant != std::numeric_limits<std::int64_t>::min()) {
                    const auto v = sub.lin->constant < 0 ? -sub.lin->constant : sub.lin->constant;
                    res.lin = LinExpr::fromConst(v);
                    res.canonical = std::to_string(v);
                } else {
                    const auto nl = scope_.env.registerNl(
                        NlDef{NlOp::Abs, "", {*sub.lin}, IntRange{0, kWideIntMax}});
                    res.lin = LinExpr::fromVar(nl);
                    res.canonical = res.lin->canonical();
                }
            }
            return res;
        }
        return parsePrimary();
    }

    ExprVal parsePrimary() {
        if (atEnd()) {
            ExprVal empty;
            empty.canonical = "?";
            return empty;
        }
        if (peek().kind == NormKind::LParen) {
            const std::size_t startPos = pos_;
            ++pos_;
            auto inner = parseLogical();
            if (!atEnd() && peek().kind == NormKind::RParen) {
                ++pos_;
                return inner;
            }
            // Fallback: consume balanced parens as opaque
            pos_ = startPos;
            int d = 0;
            std::size_t k = pos_;
            for (; k < toks_.size(); ++k) {
                if (toks_[k].kind == NormKind::LParen) ++d;
                else if (toks_[k].kind == NormKind::RParen) {
                    --d;
                    if (d == 0) { ++k; break; }
                }
            }
            ExprVal opq;
            opq.canonical = joinRange(startPos, k);
            pos_ = k;
            return opq;
        }
        const auto tok = toks_[pos_++];
        if (tok.kind == NormKind::IntLit) {
            ExprVal v;
            v.isIntTyped = true;
            v.isKnownLiteral = true;
            v.lin = LinExpr::fromConst(tok.intVal);
            v.canonical = std::to_string(tok.intVal);
            return v;
        }
        if (tok.kind == NormKind::RealLit) {
            ExprVal v;
            v.isRealTyped = true;
            v.isKnownLiteral = true;
            v.canonical = tok.text;
            return v;
        }
        if (tok.kind == NormKind::BoolLit) {
            ExprVal v;
            v.isBoolTyped = true;
            v.isKnownLiteral = true;
            v.boolConst = tok.boolVal;
            v.boolFormula = CondNode::makeConst(tok.boolVal);
            v.canonical = tok.boolVal ? "true" : "false";
            return v;
        }
        if (tok.kind == NormKind::CharLit || tok.kind == NormKind::StrLit) {
            ExprVal v;
            v.isKnownLiteral = true;
            v.canonical = tok.text;
            return v;
        }
        if (tok.kind == NormKind::Ident) {
            // IEEE 1076 array attributes on declared signals/ports/subtypes/array types:
            // X'left, X'right, X'high, X'low, X'length (with optional 1-based dim `(k)`).
            if (!atEnd() && peek().text == "'" && pos_ + 1 < toks_.size() &&
                toks_[pos_ + 1].kind == NormKind::Ident) {
                const auto attr = toks_[pos_ + 1].text;
                if (attr == "left" || attr == "right" || attr == "high" ||
                    attr == "low" || attr == "length") {
                    const std::size_t savedPos = pos_;
                    pos_ += 2;
                    std::size_t dimIdx = 0;
                    bool badDimArg = false;
                    if (!atEnd() && peek().kind == NormKind::LParen) {
                        if (pos_ + 2 < toks_.size() &&
                            toks_[pos_ + 1].kind == NormKind::IntLit &&
                            toks_[pos_ + 1].intVal >= 1 &&
                            toks_[pos_ + 2].kind == NormKind::RParen) {
                            dimIdx = static_cast<std::size_t>(toks_[pos_ + 1].intVal - 1);
                            pos_ += 3;
                        } else {
                            badDimArg = true;
                        }
                    }
                    const bool followedByChain = !atEnd() &&
                        (peek().kind == NormKind::LParen || peek().text == "'" || peek().text == ".");
                    if (!badDimArg && !followedByChain) {
                        if (const auto* dims = scope_.findObjectDims(tok.text);
                            dims && dimIdx < dims->size()) {
                            const auto& dr = (*dims)[dimIdx];
                            std::optional<LinExpr> attrLin;
                            if (attr == "left") {
                                attrLin = dr.left;
                            } else if (attr == "right") {
                                attrLin = dr.right;
                            } else if (attr == "high") {
                                attrLin = dr.descending ? dr.left : dr.right;
                            } else if (attr == "low") {
                                attrLin = dr.descending ? dr.right : dr.left;
                            } else if (attr == "length" && dr.left && dr.right) {
                                const auto& loE = dr.descending ? *dr.right : *dr.left;
                                const auto& hiE = dr.descending ? *dr.left : *dr.right;
                                if (const auto diff = LinExpr::add(hiE, loE, -1)) {
                                    if (const auto lenE = LinExpr::add(*diff, LinExpr::fromConst(1), 1)) {
                                        if (lenE->isConst()) {
                                            attrLin = LinExpr::fromConst(
                                                std::max<std::int64_t>(0, lenE->constant));
                                        } else {
                                            // Only resolve symbolic 'length when proven >= 0 under declared bounds
                                            SolverInt128 minLen = lenE->constant;
                                            bool allBounded = true;
                                            for (const auto& [v, k] : lenE->coeffs) {
                                                std::optional<IntRange> vr;
                                                if (const auto it = scope_.env.vars.find(v);
                                                    it != scope_.env.vars.end() && it->second.intRange) {
                                                    vr = it->second.intRange;
                                                } else if (const auto it2 = scope_.localTypedIntVars.find(v);
                                                           it2 != scope_.localTypedIntVars.end()) {
                                                    vr = it2->second.range;
                                                }
                                                if (!vr) { allBounded = false; break; }
                                                const auto bnd = (k > 0) ? vr->lo : vr->hi;
                                                if (bnd <= kWideIntMin / 2 || bnd >= kWideIntMax / 2) {
                                                    allBounded = false; break;
                                                }
                                                minLen += static_cast<SolverInt128>(k) * static_cast<SolverInt128>(bnd);
                                            }
                                            if (allBounded && minLen >= 0) {
                                                attrLin = *lenE;
                                            }
                                        }
                                    }
                                }
                            }
                            if (attrLin) {
                                ExprVal v;
                                v.isIntTyped = true;
                                v.lin = std::move(*attrLin);
                                v.canonical = v.lin->canonical();
                                return v;
                            }
                        }
                    }
                    pos_ = savedPos;
                }
            }

            // Handle function call / indexed / attribute access as opaque (e.g. foo(depth), sig'length)
            // Substitute active loop variables with their scoped names so split iterations remain sound.
            if (!atEnd() && (peek().kind == NormKind::LParen || peek().text == "'" || peek().text == ".")) {
                auto scopedTokText = [&](const NormTok& nt) -> std::string {
                    if (nt.kind == NormKind::Ident) {
                        if (const auto it = scope_.loopVarMap.find(nt.text);
                            it != scope_.loopVarMap.end()) {
                            return it->second;
                        }
                    }
                    return nt.text;
                };
                std::string canon = tok.text;
                while (!atEnd()) {
                    if (peek().kind == NormKind::LParen) {
                        int d = 0;
                        while (pos_ < toks_.size()) {
                            if (toks_[pos_].kind == NormKind::LParen) ++d;
                            else if (toks_[pos_].kind == NormKind::RParen) {
                                --d;
                            }
                            if (!canon.empty() && canon.back() != '(' && toks_[pos_].text != ")" &&
                                toks_[pos_].text != "(" && toks_[pos_].text != ",") {
                                canon.push_back(' ');
                            }
                            canon += scopedTokText(toks_[pos_]);
                            ++pos_;
                            if (d == 0) break;
                        }
                    } else if (peek().text == "'" || peek().text == ".") {
                        canon += peek().text;
                        ++pos_;
                        if (!atEnd()) {
                            canon += scopedTokText(peek());
                            ++pos_;
                        }
                    } else {
                        break;
                    }
                }
                ExprVal opq;
                opq.canonical = std::move(canon);
                return opq;
            }

            const std::string& name = tok.text;
            // 1. Scoped for-generate loop variable (shadows outer constants/generics)
            if (const auto it = scope_.loopVarMap.find(name); it != scope_.loopVarMap.end()) {
                ExprVal v;
                v.isIntTyped = true;
                v.varName = it->second;
                v.lin = LinExpr::fromVar(it->second);
                v.canonical = it->second;
                return v;
            }
            // 2. Local generate/block constant alias
            if (scope_.aliasDepth < 12) {
                if (const auto it = scope_.localConstExprs.find(name); it != scope_.localConstExprs.end()) {
                    ScopeLookup nextScope = scope_;
                    ++nextScope.aliasDepth;
                    ExprParser sub(it->second, nextScope);
                    return sub.parseValueExpr();
                }
            }
            // 2b. Local generate/block opaque-RHS typed integer constant
            if (const auto it = scope_.localTypedIntVars.find(name); it != scope_.localTypedIntVars.end()) {
                ExprVal v;
                v.isIntTyped = true;
                if (it->second.enclosingLoopVars.empty()) {
                    v.varName = it->second.scopedName;
                    v.lin = LinExpr::fromVar(it->second.scopedName);
                    v.canonical = it->second.scopedName;
                } else {
                    std::vector<LinExpr> args;
                    args.reserve(it->second.enclosingLoopVars.size());
                    for (const auto& lv : it->second.enclosingLoopVars) {
                        args.push_back(LinExpr::fromVar(lv));
                    }
                    const auto nl = scope_.env.registerNl(
                        NlDef{NlOp::Uninterp, it->second.scopedName, std::move(args), it->second.range});
                    v.varName = nl;
                    v.lin = LinExpr::fromVar(nl);
                    v.canonical = nl;
                }
                return v;
            }
            // 3. Declared entity generic variable (symbolic — NEVER collapsed to default!)
            if (const auto it = scope_.env.vars.find(name); it != scope_.env.vars.end()) {
                ExprVal v;
                v.varName = name;
                v.canonical = name;
                switch (it->second.kind) {
                case VarKind::Integer:
                    v.isIntTyped = true;
                    v.lin = LinExpr::fromVar(name);
                    break;
                case VarKind::Boolean:
                    v.isBoolTyped = true;
                    v.boolFormula = CondNode::makeBoolVar(name);
                    break;
                case VarKind::Real:
                    v.isRealTyped = true;
                    break;
                case VarKind::Bit:
                case VarKind::Enum:
                case VarKind::Symbolic:
                    break;
                }
                return v;
            }
            // 4. Pure architecture integer constant
            if (const auto it = scope_.env.constInts.find(name); it != scope_.env.constInts.end()) {
                ExprVal v;
                v.isIntTyped = true;
                v.isKnownLiteral = true;
                v.lin = LinExpr::fromConst(it->second);
                v.canonical = std::to_string(it->second);
                return v;
            }
            // 5. Pure architecture boolean constant
            if (const auto it = scope_.env.constBools.find(name); it != scope_.env.constBools.end()) {
                ExprVal v;
                v.isBoolTyped = true;
                v.isKnownLiteral = true;
                v.boolConst = it->second;
                v.boolFormula = CondNode::makeConst(it->second);
                v.canonical = it->second ? "true" : "false";
                return v;
            }
            // 6. Pure architecture literal constant (char / string / enum)
            if (const auto it = scope_.env.constLits.find(name); it != scope_.env.constLits.end()) {
                ExprVal v;
                v.isKnownLiteral = true;
                v.canonical = it->second;
                return v;
            }
            // 7. Generic-dependent architecture constant alias
            if (scope_.aliasDepth < 12) {
                if (const auto it = scope_.env.aliasExprs.find(name); it != scope_.env.aliasExprs.end()) {
                    ScopeLookup nextScope = scope_;
                    ++nextScope.aliasDepth;
                    ExprParser sub(it->second, nextScope);
                    return sub.parseValueExpr();
                }
            }
            // 8. Declared enum literal
            if (scope_.env.enumLiterals.contains(name)) {
                ExprVal v;
                v.isKnownLiteral = true;
                v.canonical = name;
                return v;
            }
            // 9. Undeclared identifier: could be an external package generic, enum literal, or signal.
            // Keep varName so relational context (e.g. `unknown_g < 8`) can promote to integer var,
            // while NOT falsely marking as known distinct literal unless explicitly in enumLiterals!
            ExprVal v;
            v.varName = name;
            v.canonical = name;
            return v;
        }
        ExprVal other;
        other.canonical = tok.text;
        return other;
    }
};

// Convert CondPtr into Negation Normal Form (NNF), lowering boolean equalities, XOR, and integer = / /=
inline CondPtr toNNF(const CondPtr& node, bool negated) {
    if (!node) return CondNode::makeConst(true);
    switch (node->kind) {
    case CondNode::Kind::BoolConst:
        return CondNode::makeConst(negated ? !node->constVal : node->constVal);
    case CondNode::Kind::BoolVar:
    case CondNode::Kind::Opaque:
        return negated ? CondNode::makeNot(node) : node;
    case CondNode::Kind::Not:
        return toNNF(node->children.front(), !negated);
    case CondNode::Kind::And: {
        std::vector<CondPtr> ch;
        ch.reserve(node->children.size());
        for (const auto& c : node->children) ch.push_back(toNNF(c, negated));
        return negated ? CondNode::makeOr(std::move(ch)) : CondNode::makeAnd(std::move(ch));
    }
    case CondNode::Kind::Or: {
        std::vector<CondPtr> ch;
        ch.reserve(node->children.size());
        for (const auto& c : node->children) ch.push_back(toNNF(c, negated));
        return negated ? CondNode::makeAnd(std::move(ch)) : CondNode::makeOr(std::move(ch));
    }
    case CondNode::Kind::Xor: {
        const auto& a = node->children[0];
        const auto& b = node->children[1];
        if (!negated) {
            // a xor b == (a and not b) or (not a and b)
            return CondNode::makeOr({
                CondNode::makeAnd({toNNF(a, false), toNNF(b, true)}),
                CondNode::makeAnd({toNNF(a, true), toNNF(b, false)})
            });
        }
        // not (a xor b) == (a and b) or (not a and not b)
        return CondNode::makeOr({
            CondNode::makeAnd({toNNF(a, false), toNNF(b, false)}),
            CondNode::makeAnd({toNNF(a, true), toNNF(b, true)})
        });
    }
    case CondNode::Kind::Rel: {
        const RelOp op = negated ? invertRelOp(node->relOp) : node->relOp;
        const auto& l = node->lhs;
        const auto& r = node->rhs;

        // Boolean equality / inequality: lower into pure boolean NNF
        if ((op == RelOp::Eq || op == RelOp::Ne) && (l.isBoolTyped || r.isBoolTyped)) {
            const bool wantEq = (op == RelOp::Eq);
            auto exprToBool = [](const ExprVal& e) -> CondPtr {
                if (e.boolFormula) return e.boolFormula;
                if (e.boolConst) return CondNode::makeConst(*e.boolConst);
                if (e.varName) return CondNode::makeBoolVar(*e.varName);
                return CondNode::makeOpaque(e.canonical);
            };
            if (r.boolConst) {
                const bool flip = (*r.boolConst != wantEq);
                return toNNF(exprToBool(l), flip);
            }
            if (l.boolConst) {
                const bool flip = (*l.boolConst != wantEq);
                return toNNF(exprToBool(r), flip);
            }
            if (l.isBoolTyped && r.isBoolTyped) {
                const auto bl = exprToBool(l);
                const auto br = exprToBool(r);
                if (wantEq) {
                    return CondNode::makeOr({
                        CondNode::makeAnd({toNNF(bl, false), toNNF(br, false)}),
                        CondNode::makeAnd({toNNF(bl, true), toNNF(br, true)})
                    });
                }
                return CondNode::makeOr({
                    CondNode::makeAnd({toNNF(bl, false), toNNF(br, true)}),
                    CondNode::makeAnd({toNNF(bl, true), toNNF(br, false)})
                });
            }
        }

        // Integer linear equality / disequality: lower into <= / < / >
        if (l.isIntTyped && r.isIntTyped && l.lin && r.lin && !l.isRealTyped && !r.isRealTyped) {
            if (op == RelOp::Eq) {
                return CondNode::makeAnd({
                    CondNode::makeRel(RelOp::Le, l, r),
                    CondNode::makeRel(RelOp::Ge, l, r)
                });
            }
            if (op == RelOp::Ne) {
                return CondNode::makeOr({
                    CondNode::makeRel(RelOp::Lt, l, r),
                    CondNode::makeRel(RelOp::Gt, l, r)
                });
            }
        }
        return CondNode::makeRel(op, l, r);
    }
    }
    return node;
}

struct LinConstraint {
    std::map<std::string, std::int64_t> coeffs;
    std::int64_t rhs{0}; // sum(coeffs[v] * v) <= rhs
};

// Pure integer linear feasibility check (interval + fixed substitution + GCD + Bellman-Ford + Fourier-Motzkin).
// Returns true ONLY when proven UNSAT. Modifies `active`, `lo`, `hi` in place with tightened bounds.
inline bool isPureLinearSystemUnsat(std::vector<LinConstraint>& active,
                                    std::map<std::string, std::int64_t>& lo,
                                    std::map<std::string, std::int64_t>& hi) {
    // Fixed-point interval propagation + fixed-variable substitution
    for (int iter = 0; iter < 64; ++iter) {
        bool changed = false;
        std::vector<LinConstraint> simplified;
        simplified.reserve(active.size());
        for (const auto& c : active) {
            LinConstraint nc;
            SolverInt128 rhs128 = c.rhs;
            bool overflow = false;
            for (const auto& [v, k] : c.coeffs) {
                if (k == 0) continue;
                if (lo[v] == hi[v]) {
                    rhs128 -= static_cast<SolverInt128>(k) * static_cast<SolverInt128>(lo[v]);
                    if (rhs128 < std::numeric_limits<std::int64_t>::min() / 4 ||
                        rhs128 > std::numeric_limits<std::int64_t>::max() / 4) {
                        overflow = true;
                        break;
                    }
                } else {
                    nc.coeffs[v] = k;
                }
            }
            if (overflow) continue;
            nc.rhs = static_cast<std::int64_t>(rhs128);
            if (nc.coeffs.empty()) {
                if (0 > nc.rhs) return true;
                continue;
            }
            if (nc.coeffs.size() == 1) {
                const auto& [v, k] = *nc.coeffs.begin();
                if (k > 0) {
                    const auto ub = floorDiv(nc.rhs, k);
                    if (ub < hi[v]) { hi[v] = ub; changed = true; }
                } else {
                    const auto lb = ceilDiv(-nc.rhs, -k);
                    if (lb > lo[v]) { lo[v] = lb; changed = true; }
                }
                if (lo[v] > hi[v]) return true;
                continue;
            }
            SolverInt128 minLhs = 0;
            bool wide = false;
            for (const auto& [v, k] : nc.coeffs) {
                const auto bnd = (k > 0) ? lo[v] : hi[v];
                if (bnd <= kWideIntMin / 2 || bnd >= kWideIntMax / 2) {
                    wide = true;
                    break;
                }
                minLhs += static_cast<SolverInt128>(k) * static_cast<SolverInt128>(bnd);
            }
            if (!wide) {
                if (minLhs > static_cast<SolverInt128>(nc.rhs)) return true;
                for (const auto& [v, k] : nc.coeffs) {
                    const auto termMin = static_cast<SolverInt128>(k) *
                                         static_cast<SolverInt128>((k > 0) ? lo[v] : hi[v]);
                    const SolverInt128 rem = static_cast<SolverInt128>(nc.rhs) - (minLhs - termMin);
                    if (rem < std::numeric_limits<std::int64_t>::min() / 4 ||
                        rem > std::numeric_limits<std::int64_t>::max() / 4) {
                        continue;
                    }
                    const auto rem64 = static_cast<std::int64_t>(rem);
                    if (k > 0) {
                        const auto ub = floorDiv(rem64, k);
                        if (ub < hi[v]) { hi[v] = ub; changed = true; }
                    } else {
                        const auto lb = ceilDiv(-rem64, -k);
                        if (lb > lo[v]) { lo[v] = lb; changed = true; }
                    }
                    if (lo[v] > hi[v]) return true;
                }
            }
            simplified.push_back(std::move(nc));
        }
        active = std::move(simplified);
        if (!changed) break;
    }

    if (active.empty()) return false;

    // GCD divisibility test on exact equalities (pairs E <= k and -E <= -k)
    for (std::size_t i = 0; i < active.size(); ++i) {
        for (std::size_t j = i + 1; j < active.size(); ++j) {
            if (active[i].coeffs.size() != active[j].coeffs.size()) continue;
            bool negatedPair = true;
            for (const auto& [v, k] : active[i].coeffs) {
                const auto it = active[j].coeffs.find(v);
                if (it == active[j].coeffs.end() || it->second != -k) {
                    negatedPair = false;
                    break;
                }
            }
            if (!negatedPair) continue;
            if (active[i].rhs < -active[j].rhs) return true;
            if (active[i].rhs == -active[j].rhs) {
                std::int64_t g = 0;
                for (const auto& [_, k] : active[i].coeffs) {
                    const auto ak = k < 0 ? -k : k;
                    g = (g == 0) ? ak : std::gcd(g, ak);
                }
                if (g > 1 && (active[i].rhs % g) != 0) return true;
            }
        }
    }

    // Difference-constraint graph + Bellman-Ford negative-cycle detection
    {
        std::vector<std::string> varNames;
        std::map<std::string, std::size_t> varIdx;
        for (const auto& [v, _] : lo) {
            varIdx[v] = varNames.size();
            varNames.push_back(v);
        }
        const std::size_t zeroNode = varNames.size();
        const std::size_t numNodes = zeroNode + 1;
        struct Edge { std::size_t u; std::size_t v; std::int64_t w; };
        std::vector<Edge> edges;
        for (std::size_t i = 0; i < varNames.size(); ++i) {
            const auto& v = varNames[i];
            if (hi[v] < kWideIntMax / 2) edges.push_back({zeroNode, i, hi[v]});
            if (lo[v] > kWideIntMin / 2) edges.push_back({i, zeroNode, -lo[v]});
        }
        for (const auto& c : active) {
            if (c.coeffs.size() != 2) continue;
            auto it = c.coeffs.begin();
            const auto& [v1, k1] = *it++;
            const auto& [v2, k2] = *it;
            if (k1 + k2 != 0) continue;
            if (k1 > 0) {
                edges.push_back({varIdx[v2], varIdx[v1], floorDiv(c.rhs, k1)});
            } else {
                edges.push_back({varIdx[v1], varIdx[v2], floorDiv(c.rhs, k2)});
            }
        }
        if (!edges.empty()) {
            std::vector<SolverInt128> dist(numNodes, 0);
            for (std::size_t step = 0; step < numNodes; ++step) {
                bool updated = false;
                for (const auto& e : edges) {
                    const SolverInt128 cand = dist[e.u] + static_cast<SolverInt128>(e.w);
                    if (cand < dist[e.v]) {
                        dist[e.v] = cand;
                        updated = true;
                        if (step + 1 == numNodes) return true;
                    }
                }
                if (!updated) break;
            }
        }
    }

    // Bounded single-step Fourier-Motzkin pair elimination for general linear constraints
    // with integer GCD tightening (g*E <= r => E <= floor(r/g)).
    {
        auto normalizeByGcd = [](LinConstraint& c) {
            std::int64_t g = 0;
            for (const auto& [_, k] : c.coeffs) {
                const auto ak = k < 0 ? -k : k;
                g = (g == 0) ? ak : std::gcd(g, ak);
            }
            if (g > 1) {
                for (auto& [_, k] : c.coeffs) k /= g;
                c.rhs = floorDiv(c.rhs, g);
            }
        };
        std::vector<LinConstraint> derived;
        int pairChecks = 0;
        for (const auto& [pivot, _] : lo) {
            std::vector<std::size_t> posIdx;
            std::vector<std::size_t> negIdx;
            for (std::size_t i = 0; i < active.size(); ++i) {
                const auto it = active[i].coeffs.find(pivot);
                if (it == active[i].coeffs.end()) continue;
                if (it->second > 0) posIdx.push_back(i);
                else if (it->second < 0) negIdx.push_back(i);
            }
            for (std::size_t pi : posIdx) {
                const auto a = active[pi].coeffs.at(pivot);
                for (std::size_t ni : negIdx) {
                    if (++pairChecks > 256) break;
                    const auto b = -active[ni].coeffs.at(pivot);
                    const auto g = std::gcd(a, b);
                    const auto ma = b / g;
                    const auto mb = a / g;
                    const SolverInt128 newRhs128 = static_cast<SolverInt128>(ma) * active[pi].rhs +
                                               static_cast<SolverInt128>(mb) * active[ni].rhs;
                    if (newRhs128 < std::numeric_limits<std::int64_t>::min() / 4 ||
                        newRhs128 > std::numeric_limits<std::int64_t>::max() / 4) {
                        continue;
                    }
                    std::map<std::string, std::int64_t> comb;
                    bool ok = true;
                    for (const auto& [v, k] : active[pi].coeffs) {
                        if (v == pivot) continue;
                        const SolverInt128 val = static_cast<SolverInt128>(ma) * k;
                        if (val < std::numeric_limits<std::int64_t>::min() / 4 ||
                            val > std::numeric_limits<std::int64_t>::max() / 4) {
                            ok = false; break;
                        }
                        comb[v] = static_cast<std::int64_t>(val);
                    }
                    if (!ok) continue;
                    for (const auto& [v, k] : active[ni].coeffs) {
                        if (v == pivot) continue;
                        const SolverInt128 val = static_cast<SolverInt128>(comb[v]) + static_cast<SolverInt128>(mb) * k;
                        if (val < std::numeric_limits<std::int64_t>::min() / 4 ||
                            val > std::numeric_limits<std::int64_t>::max() / 4) {
                            ok = false; break;
                        }
                        if (val == 0) comb.erase(v);
                        else comb[v] = static_cast<std::int64_t>(val);
                    }
                    if (!ok) continue;
                    LinConstraint dc{std::move(comb), static_cast<std::int64_t>(newRhs128)};
                    if (dc.coeffs.empty()) {
                        if (0 > dc.rhs) return true;
                        continue;
                    }
                    normalizeByGcd(dc);
                    if (dc.coeffs.size() == 1) {
                        const auto& [v, k] = *dc.coeffs.begin();
                        if (k > 0 && floorDiv(dc.rhs, k) < lo[v]) return true;
                        if (k < 0 && ceilDiv(-dc.rhs, -k) > hi[v]) return true;
                    } else {
                        SolverInt128 minLhs = 0;
                        bool wide = false;
                        for (const auto& [v, k] : dc.coeffs) {
                            const auto bnd = (k > 0) ? lo[v] : hi[v];
                            if (bnd <= kWideIntMin / 2 || bnd >= kWideIntMax / 2) { wide = true; break; }
                            minLhs += static_cast<SolverInt128>(k) * static_cast<SolverInt128>(bnd);
                        }
                        if (!wide && minLhs > static_cast<SolverInt128>(dc.rhs)) return true;
                        if (derived.size() < 128) derived.push_back(std::move(dc));
                    }
                }
                if (pairChecks > 256) break;
            }
            if (pairChecks > 256) break;
        }
        // Check direct negated-pair contradictions among GCD-tightened derived constraints
        for (std::size_t i = 0; i < derived.size(); ++i) {
            for (std::size_t j = i + 1; j < derived.size(); ++j) {
                if (derived[i].coeffs.size() != derived[j].coeffs.size()) continue;
                bool neg = true;
                for (const auto& [v, k] : derived[i].coeffs) {
                    const auto it = derived[j].coeffs.find(v);
                    if (it == derived[j].coeffs.end() || it->second != -k) { neg = false; break; }
                }
                if (neg && derived[i].rhs < -derived[j].rhs) return true;
            }
        }
    }

    return false;
}

inline bool isConjunctionUnsat(const std::vector<CondPtr>& atoms,
                               const VhdlEnv& env,
                               const std::map<std::string, NlDef>& nlDefs,
                               const std::map<std::string, IntRange>& extraVarRanges) {
    std::set<std::string> posBool;
    std::set<std::string> negBool;
    std::set<std::string> posOpaque;
    std::set<std::string> negOpaque;

    // Discrete/symbolic equality union-find
    std::map<std::string, std::string> ufParent;
    std::map<std::string, bool> isLiteralKey;
    auto ufFind = [&](auto&& self, const std::string& x) -> std::string {
        auto it = ufParent.find(x);
        if (it == ufParent.end() || it->second == x) return x;
        return it->second = self(self, it->second);
    };
    auto ufUnion = [&](const std::string& a, const std::string& b) {
        const auto ra = ufFind(ufFind, a);
        const auto rb = ufFind(ufFind, b);
        if (ra != rb) ufParent[ra] = rb;
    };

    struct SymRel {
        RelOp op;
        ExprVal lhs;
        ExprVal rhs;
    };
    std::vector<SymRel> symRels;
    std::vector<LinConstraint> linCons;

    for (const auto& a : atoms) {
        if (!a) continue;
        if (a->kind == CondNode::Kind::BoolConst) {
            if (!a->constVal) return true;
            continue;
        }
        if (a->kind == CondNode::Kind::BoolVar) {
            if (negBool.contains(a->text)) return true;
            posBool.insert(a->text);
            continue;
        }
        if (a->kind == CondNode::Kind::Opaque) {
            if (negOpaque.contains(a->text)) return true;
            posOpaque.insert(a->text);
            continue;
        }
        if (a->kind == CondNode::Kind::Not && !a->children.empty()) {
            const auto& inner = a->children.front();
            if (inner->kind == CondNode::Kind::BoolVar) {
                if (posBool.contains(inner->text)) return true;
                negBool.insert(inner->text);
            } else if (inner->kind == CondNode::Kind::Opaque) {
                if (posOpaque.contains(inner->text)) return true;
                negOpaque.insert(inner->text);
            }
            continue;
        }
        if (a->kind == CondNode::Kind::Rel) {
            const auto& l = a->lhs;
            const auto& r = a->rhs;
            if (l.isIntTyped && r.isIntTyped && l.lin && r.lin && !l.isRealTyped && !r.isRealTyped) {
                std::optional<LinExpr> diff;
                std::int64_t adjust = 0;
                if (a->relOp == RelOp::Le) {
                    diff = LinExpr::add(*l.lin, *r.lin, -1);
                } else if (a->relOp == RelOp::Lt) {
                    diff = LinExpr::add(*l.lin, *r.lin, -1);
                    adjust = -1;
                } else if (a->relOp == RelOp::Ge) {
                    diff = LinExpr::add(*r.lin, *l.lin, -1);
                } else if (a->relOp == RelOp::Gt) {
                    diff = LinExpr::add(*r.lin, *l.lin, -1);
                    adjust = -1;
                }
                if (diff) {
                    const SolverInt128 rhs128 = -static_cast<SolverInt128>(diff->constant) +
                                            static_cast<SolverInt128>(adjust);
                    if (rhs128 >= std::numeric_limits<std::int64_t>::min() / 4 &&
                        rhs128 <= std::numeric_limits<std::int64_t>::max() / 4) {
                        linCons.push_back(LinConstraint{std::move(diff->coeffs),
                                                        static_cast<std::int64_t>(rhs128)});
                    }
                }
                continue;
            }
            if (a->relOp == RelOp::Eq) {
                ufParent.try_emplace(l.canonical, l.canonical);
                ufParent.try_emplace(r.canonical, r.canonical);
                if (l.isKnownLiteral) isLiteralKey[l.canonical] = true;
                if (r.isKnownLiteral) isLiteralKey[r.canonical] = true;
                ufUnion(l.canonical, r.canonical);
            }
            symRels.push_back(SymRel{a->relOp, l, r});
        }
    }

    // 1. Check discrete equivalence classes for conflicting known literals
    if (!ufParent.empty()) {
        std::map<std::string, std::string> classLiteral;
        for (const auto& [k, _] : ufParent) {
            if (!isLiteralKey[k]) continue;
            const auto root = ufFind(ufFind, k);
            const auto [it, inserted] = classLiteral.try_emplace(root, k);
            if (!inserted && it->second != k) return true;
        }
        std::map<std::string, std::string> classExternalEnum;
        for (const auto& rel : symRels) {
            if (rel.op != RelOp::Eq) continue;
            auto checkEnumLike = [&](const ExprVal& varSide, const ExprVal& valSide) -> bool {
                if (!varSide.varName || !env.vars.contains(*varSide.varName)) return false;
                if (valSide.isKnownLiteral || !valSide.varName) return false;
                if (env.vars.contains(*valSide.varName) || env.declaredSignals.contains(*valSide.varName)) {
                    return false;
                }
                const auto root = ufFind(ufFind, varSide.canonical);
                const auto [it, inserted] = classExternalEnum.try_emplace(root, valSide.canonical);
                return !inserted && it->second != valSide.canonical;
            };
            if (checkEnumLike(rel.lhs, rel.rhs) || checkEnumLike(rel.rhs, rel.lhs)) return true;
        }
    }

    // 2. Check symbolic disequalities, finite-domain exhaustion, and direct ordering contradictions
    std::map<std::string, std::set<std::string>> forbiddenVals;
    for (const auto& rel : symRels) {
        if (rel.op == RelOp::Ne) {
            if (rel.lhs.canonical == rel.rhs.canonical) return true;
            if (ufParent.contains(rel.lhs.canonical) && ufParent.contains(rel.rhs.canonical) &&
                ufFind(ufFind, rel.lhs.canonical) == ufFind(ufFind, rel.rhs.canonical)) {
                return true;
            }
            if (rel.lhs.varName && rel.rhs.isKnownLiteral) {
                forbiddenVals[*rel.lhs.varName].insert(rel.rhs.canonical);
            } else if (rel.rhs.varName && rel.lhs.isKnownLiteral) {
                forbiddenVals[*rel.rhs.varName].insert(rel.lhs.canonical);
            }
        }
    }
    for (const auto& [vName, forbid] : forbiddenVals) {
        const auto it = env.vars.find(vName);
        if (it == env.vars.end()) continue;
        if (it->second.kind == VarKind::Bit) {
            if (forbid.contains("'0'") && forbid.contains("'1'")) return true;
        } else if (it->second.kind == VarKind::Enum && it->second.enumType) {
            const auto et = env.enumTypes.find(*it->second.enumType);
            if (et != env.enumTypes.end() && !et->second.empty()) {
                bool allForbidden = true;
                for (const auto& lit : et->second) {
                    if (!forbid.contains(lit)) { allForbidden = false; break; }
                }
                if (allForbidden) return true;
            }
        }
    }
    for (std::size_t i = 0; i < symRels.size(); ++i) {
        for (std::size_t j = i + 1; j < symRels.size(); ++j) {
            auto normPair = [](const SymRel& r) -> std::tuple<std::string, RelOp, std::string> {
                if (r.lhs.canonical <= r.rhs.canonical) {
                    return {r.lhs.canonical, r.op, r.rhs.canonical};
                }
                return {r.rhs.canonical, flipRelOp(r.op), r.lhs.canonical};
            };
            const auto [la, opa, ra] = normPair(symRels[i]);
            const auto [lb, opb, rb] = normPair(symRels[j]);
            if (la != lb || ra != rb) continue;
            if (opa == invertRelOp(opb)) return true;
            if ((opa == RelOp::Lt && (opb == RelOp::Eq || opb == RelOp::Gt || opb == RelOp::Ge)) ||
                (opa == RelOp::Gt && (opb == RelOp::Eq || opb == RelOp::Lt || opb == RelOp::Le)) ||
                (opa == RelOp::Le && opb == RelOp::Gt) ||
                (opa == RelOp::Ge && opb == RelOp::Lt) ||
                (opa == RelOp::Eq && (opb == RelOp::Lt || opb == RelOp::Gt || opb == RelOp::Ne))) {
                return true;
            }
        }
    }

    // 3. Integer linear + nonlinear congruence-closure + bounded exact evaluation solver
    std::map<std::string, std::int64_t> lo;
    std::map<std::string, std::int64_t> hi;
    // Affine equality union-find: v == root + eqOff[v]
    std::map<std::string, std::string> eqParent;
    std::map<std::string, std::int64_t> eqOff;
    constexpr const char* kZeroRoot = "$ZERO";
    auto eqFind = [&](auto&& self, const std::string& x) -> std::pair<std::string, std::int64_t> {
        auto it = eqParent.find(x);
        if (it == eqParent.end() || it->second == x) return {x, 0};
        const auto [r, rOff] = self(self, it->second);
        const SolverInt128 sum = static_cast<SolverInt128>(eqOff[x]) + static_cast<SolverInt128>(rOff);
        if (sum >= std::numeric_limits<std::int64_t>::min() / 4 &&
            sum <= std::numeric_limits<std::int64_t>::max() / 4) {
            eqParent[x] = r;
            eqOff[x] = static_cast<std::int64_t>(sum);
            return {r, eqOff[x]};
        }
        return {x, 0};
    };

    if (!linCons.empty()) {
    auto initVarBound = [&](auto&& self, const std::string& v) -> bool {
        if (lo.contains(v)) return true;
        if (const auto it = env.vars.find(v); it != env.vars.end() && it->second.intRange) {
            lo[v] = it->second.intRange->lo;
            hi[v] = it->second.intRange->hi;
        } else if (const auto it2 = extraVarRanges.find(v); it2 != extraVarRanges.end()) {
            lo[v] = it2->second.lo;
            hi[v] = it2->second.hi;
        } else if (const auto it3 = nlDefs.find(v); it3 != nlDefs.end()) {
            if (it3->second.intRange) {
                lo[v] = it3->second.intRange->lo;
                hi[v] = it3->second.intRange->hi;
            } else {
                lo[v] = kWideIntMin;
                hi[v] = kWideIntMax;
            }
            for (const auto& arg : it3->second.args) {
                for (const auto& [av, _] : arg.coeffs) {
                    if (!self(self, av)) return false;
                }
            }
        } else {
            lo[v] = kWideIntMin;
            hi[v] = kWideIntMax;
        }
        return lo[v] <= hi[v];
    };
    for (const auto& c : linCons) {
        for (const auto& [v, _] : c.coeffs) {
            if (!initVarBound(initVarBound, v)) return true;
        }
    }

    // Returns false on contradiction (UNSAT)
    auto eqUnion = [&](const std::string& a, const std::string& b, std::int64_t delta, bool& changed) -> bool {
        // Assert: a == b + delta
        auto [ra, oa] = eqFind(eqFind, a);
        auto [rb, ob] = eqFind(eqFind, b);
        const SolverInt128 d128 = static_cast<SolverInt128>(ob) + static_cast<SolverInt128>(delta) - static_cast<SolverInt128>(oa);
        if (d128 < std::numeric_limits<std::int64_t>::min() / 4 ||
            d128 > std::numeric_limits<std::int64_t>::max() / 4) {
            return true;
        }
        const auto d64 = static_cast<std::int64_t>(d128);
        if (ra == rb) {
            return d64 == 0;
        }
        if (ra == kZeroRoot) {
            eqParent[rb] = kZeroRoot;
            eqOff[rb] = -d64;
        } else {
            eqParent[ra] = rb;
            eqOff[ra] = d64;
        }
        changed = true;
        return true;
    };

    auto evalLinBounds = [&](const LinExpr& e) -> std::optional<std::pair<std::int64_t, std::int64_t>> {
        SolverInt128 minV = e.constant;
        SolverInt128 maxV = e.constant;
        for (const auto& [v, k] : e.coeffs) {
            if (!lo.contains(v)) return std::nullopt;
            const auto lv = lo[v];
            const auto hv = hi[v];
            if (lv <= kWideIntMin / 2 || hv >= kWideIntMax / 2) return std::nullopt;
            if (k > 0) {
                minV += static_cast<SolverInt128>(k) * lv;
                maxV += static_cast<SolverInt128>(k) * hv;
            } else {
                minV += static_cast<SolverInt128>(k) * hv;
                maxV += static_cast<SolverInt128>(k) * lv;
            }
            if (minV < std::numeric_limits<std::int64_t>::min() / 4 ||
                maxV > std::numeric_limits<std::int64_t>::max() / 4) {
                return std::nullopt;
            }
        }
        return std::make_pair(static_cast<std::int64_t>(minV), static_cast<std::int64_t>(maxV));
    };

    auto normalizeLinWithEq = [&](const LinExpr& e) -> std::optional<LinExpr> {
        LinExpr out;
        SolverInt128 c = e.constant;
        for (const auto& [v, k] : e.coeffs) {
            const auto [r, off] = eqFind(eqFind, v);
            c += static_cast<SolverInt128>(k) * static_cast<SolverInt128>(off);
            if (c < std::numeric_limits<std::int64_t>::min() / 4 ||
                c > std::numeric_limits<std::int64_t>::max() / 4) {
                return std::nullopt;
            }
            if (r != kZeroRoot) {
                const SolverInt128 nv = static_cast<SolverInt128>(out.coeffs[r]) + static_cast<SolverInt128>(k);
                if (nv < std::numeric_limits<std::int64_t>::min() / 4 ||
                    nv > std::numeric_limits<std::int64_t>::max() / 4) {
                    return std::nullopt;
                }
                if (nv == 0) out.coeffs.erase(r);
                else out.coeffs[r] = static_cast<std::int64_t>(nv);
            }
        }
        out.constant = static_cast<std::int64_t>(c);
        return out;
    };

    std::vector<LinConstraint> active = linCons;

    // Layer A: Fixed-point linear interval tightening + affine equality union-find +
    // nonlinear congruence closure + sound nonlinear axioms.
    for (int outer = 0; outer < 16; ++outer) {
        bool outerChanged = false;
        if (isPureLinearSystemUnsat(active, lo, hi)) return true;

        // 1. Register fixed variables into affine equality union-find
        for (const auto& [v, lv] : lo) {
            if (lv == hi[v]) {
                if (!eqUnion(v, kZeroRoot, lv, outerChanged)) return true;
            }
        }

        // 2. Extract 2-variable difference equalities from active pairs (E <= r and -E <= -r)
        for (std::size_t i = 0; i < active.size(); ++i) {
            if (active[i].coeffs.size() != 2) continue;
            auto it1 = active[i].coeffs.begin();
            const auto [v1, k1] = *it1++;
            const auto [v2, k2] = *it1;
            if (k1 + k2 != 0) continue;
            for (std::size_t j = i + 1; j < active.size(); ++j) {
                if (active[j].coeffs.size() != 2) continue;
                const auto f1 = active[j].coeffs.find(v1);
                const auto f2 = active[j].coeffs.find(v2);
                if (f1 == active[j].coeffs.end() || f2 == active[j].coeffs.end()) continue;
                if (f1->second != -k1 || f2->second != -k2) continue;
                if (active[i].rhs < -active[j].rhs) return true;
                if (active[i].rhs == -active[j].rhs) {
                    const auto ak = k1 > 0 ? k1 : -k1;
                    if ((active[i].rhs % ak) != 0) return true;
                    const auto delta = active[i].rhs / ak;
                    if (k1 > 0) {
                        if (!eqUnion(v1, v2, delta, outerChanged)) return true;
                    } else {
                        if (!eqUnion(v2, v1, delta, outerChanged)) return true;
                    }
                }
            }
        }

        // 3. Propagate bounds across affine equivalence classes
        {
            std::map<std::string, std::int64_t> rootLo;
            std::map<std::string, std::int64_t> rootHi;
            for (const auto& [v, lv] : lo) {
                const auto [r, off] = eqFind(eqFind, v);
                if (r == kZeroRoot) {
                    if (off < lo[v] || off > hi[v]) return true;
                    if (lo[v] != off || hi[v] != off) {
                        lo[v] = off;
                        hi[v] = off;
                        outerChanged = true;
                    }
                    continue;
                }
                const auto [itL, insL] = rootLo.try_emplace(r, kWideIntMin);
                const auto [itH, insH] = rootHi.try_emplace(r, kWideIntMax);
                (void)insL; (void)insH;
                if (lv > kWideIntMin / 2) itL->second = std::max(itL->second, lv - off);
                if (hi[v] < kWideIntMax / 2) itH->second = std::min(itH->second, hi[v] - off);
            }
            for (const auto& [r, rl] : rootLo) {
                if (rl > rootHi[r]) return true;
            }
            for (auto& [v, lv] : lo) {
                const auto [r, off] = eqFind(eqFind, v);
                if (r == kZeroRoot) continue;
                if (rootLo[r] > kWideIntMin / 2) {
                    const auto nl = rootLo[r] + off;
                    if (nl > lv) { lv = nl; outerChanged = true; }
                }
                if (rootHi[r] < kWideIntMax / 2) {
                    const auto nh = rootHi[r] + off;
                    if (nh < hi[v]) { hi[v] = nh; outerChanged = true; }
                }
                if (lv > hi[v]) return true;
            }
        }

        // 4. Substitute affine equality representatives into active constraints
        {
            bool substAny = false;
            std::vector<LinConstraint> rewritten;
            rewritten.reserve(active.size());
            for (const auto& c : active) {
                LinExpr e;
                e.coeffs = c.coeffs;
                e.constant = 0;
                const auto norm = normalizeLinWithEq(e);
                if (!norm) {
                    rewritten.push_back(c);
                    continue;
                }
                const SolverInt128 nr = static_cast<SolverInt128>(c.rhs) - static_cast<SolverInt128>(norm->constant);
                if (nr < std::numeric_limits<std::int64_t>::min() / 4 ||
                    nr > std::numeric_limits<std::int64_t>::max() / 4) {
                    rewritten.push_back(c);
                    continue;
                }
                if (norm->coeffs != c.coeffs || static_cast<std::int64_t>(nr) != c.rhs) {
                    substAny = true;
                }
                if (norm->coeffs.empty()) {
                    if (0 > nr) return true;
                    continue;
                }
                rewritten.push_back(LinConstraint{norm->coeffs, static_cast<std::int64_t>(nr)});
            }
            if (substAny) {
                active = std::move(rewritten);
                outerChanged = true;
            }
        }

        // 5. Congruence closure over active $nl terms
        if (!nlDefs.empty()) {
            std::map<std::string, std::string> sigToNlVar;
            for (const auto& [v, _] : lo) {
                const auto it = nlDefs.find(v);
                if (it == nlDefs.end()) continue;
                const auto& def = it->second;
                std::vector<LinExpr> normArgs;
                bool ok = true;
                for (const auto& arg : def.args) {
                    const auto na = normalizeLinWithEq(arg);
                    if (!na) { ok = false; break; }
                    normArgs.push_back(*na);
                }
                if (!ok) continue;
                const auto sig = makeNlVarName(def.op, def.tag, normArgs);
                const auto [sit, inserted] = sigToNlVar.try_emplace(sig, v);
                if (!inserted) {
                    const auto [r1, o1] = eqFind(eqFind, sit->second);
                    const auto [r2, o2] = eqFind(eqFind, v);
                    if (r1 != r2 || o1 != o2) {
                        if (!eqUnion(sit->second, v, 0, outerChanged)) return true;
                        active.push_back(LinConstraint{{{sit->second, 1}, {v, -1}}, 0});
                        active.push_back(LinConstraint{{{sit->second, -1}, {v, 1}}, 0});
                        outerChanged = true;
                    }
                }
            }

            // 6. Sound nonlinear axioms (exact constant collapse + monotonic bounds)
            for (const auto& [v, _] : lo) {
                const auto it = nlDefs.find(v);
                if (it == nlDefs.end()) continue;
                const auto& def = it->second;
                if (def.op == NlOp::Uninterp) continue;

                std::vector<std::optional<std::pair<std::int64_t, std::int64_t>>> argBounds;
                bool allFixed = true;
                std::vector<std::int64_t> fixedVals;
                for (const auto& arg : def.args) {
                    const auto b = evalLinBounds(arg);
                    argBounds.push_back(b);
                    if (b && b->first == b->second) {
                        fixedVals.push_back(b->first);
                    } else {
                        allFixed = false;
                    }
                }
                if (allFixed) {
                    if (const auto exact = evalNlConcrete(def.op, fixedVals)) {
                        if (*exact < lo[v] || *exact > hi[v]) return true;
                        if (lo[v] != *exact || hi[v] != *exact) {
                            lo[v] = *exact;
                            hi[v] = *exact;
                            if (!eqUnion(v, kZeroRoot, *exact, outerChanged)) return true;
                            outerChanged = true;
                        }
                    }
                    continue;
                }
                if (def.op == NlOp::Pow && def.args.size() == 2 &&
                    argBounds[0] && argBounds[0]->first == argBounds[0]->second &&
                    argBounds[0]->first >= 2 && argBounds[1] && argBounds[1]->first >= 0) {
                    const auto base = argBounds[0]->first;
                    if (lo[v] < 1) { lo[v] = 1; outerChanged = true; }
                    if (argBounds[1]->first <= 30) {
                        if (const auto lb = evalNlConcrete(NlOp::Pow, {base, argBounds[1]->first})) {
                            if (*lb > lo[v]) { lo[v] = *lb; outerChanged = true; }
                        }
                    }
                    if (argBounds[1]->second >= argBounds[1]->first && argBounds[1]->second <= 30) {
                        if (const auto ub = evalNlConcrete(NlOp::Pow, {base, argBounds[1]->second})) {
                            if (*ub < hi[v]) { hi[v] = *ub; outerChanged = true; }
                        }
                    }
                    if (lo[v] > hi[v]) return true;
                } else if (def.op == NlOp::Abs && def.args.size() == 1 && argBounds[0]) {
                    if (lo[v] < 0) { lo[v] = 0; outerChanged = true; }
                    if (lo[v] > hi[v]) return true;
                } else if (def.op == NlOp::Div && def.args.size() == 2 &&
                           argBounds[0] && argBounds[0]->first >= 0 &&
                           argBounds[1] && argBounds[1]->first == argBounds[1]->second &&
                           argBounds[1]->first >= 1) {
                    const auto d = argBounds[1]->first;
                    const auto lb = argBounds[0]->first / d;
                    if (lb > lo[v]) { lo[v] = lb; outerChanged = true; }
                    if (argBounds[0]->second < kWideIntMax / 2) {
                        const auto ub = argBounds[0]->second / d;
                        if (ub < hi[v]) { hi[v] = ub; outerChanged = true; }
                    }
                    if (lo[v] > hi[v]) return true;
                } else if (def.op == NlOp::Rem && def.args.size() == 2 &&
                           argBounds[0] && argBounds[0]->first >= 0 &&
                           argBounds[1] && argBounds[1]->first >= 1) {
                    if (lo[v] < 0) { lo[v] = 0; outerChanged = true; }
                    if (argBounds[1]->second < kWideIntMax / 2 && argBounds[1]->second - 1 < hi[v]) {
                        hi[v] = argBounds[1]->second - 1;
                        outerChanged = true;
                    }
                    if (lo[v] > hi[v]) return true;
                } else if (def.op == NlOp::Mod && def.args.size() == 2 &&
                           argBounds[1] && argBounds[1]->first >= 1) {
                    if (lo[v] < 0) { lo[v] = 0; outerChanged = true; }
                    if (argBounds[1]->second < kWideIntMax / 2 && argBounds[1]->second - 1 < hi[v]) {
                        hi[v] = argBounds[1]->second - 1;
                        outerChanged = true;
                    }
                    if (lo[v] > hi[v]) return true;
                }
            }
        }

        if (!outerChanged) break;
    }

    // Layer B: Bounded finite-domain exact evaluation when evaluable nonlinear terms remain.
    if (!nlDefs.empty()) {
        std::vector<std::string> evalOrder;
        std::set<std::string> visitedNl;
        std::set<std::string> baseVars;
        auto collectNl = [&](auto&& self, const std::string& v) -> bool {
            const auto it = nlDefs.find(v);
            if (it == nlDefs.end()) {
                baseVars.insert(v);
                return true;
            }
            if (it->second.op == NlOp::Uninterp) return false;
            if (visitedNl.contains(v)) return true;
            for (const auto& arg : it->second.args) {
                for (const auto& [av, _] : arg.coeffs) {
                    if (!self(self, av)) return false;
                }
            }
            visitedNl.insert(v);
            evalOrder.push_back(v);
            return true;
        };
        for (const auto& [v, _] : lo) {
            if (nlDefs.contains(v)) {
                collectNl(collectNl, v);
            }
        }
        if (!evalOrder.empty() && !baseVars.empty()) {
            // Group base variables by affine equality union-find root (excluding $ZERO)
            struct RootDomain {
                std::string root;
                std::int64_t rLo{kWideIntMin};
                std::int64_t rHi{kWideIntMax};
                std::vector<std::pair<std::string, std::int64_t>> members;
            };
            std::map<std::string, RootDomain> rootMap;
            std::map<std::string, std::int64_t> fixedBase;
            for (const auto& bv : baseVars) {
                const auto [r, off] = eqFind(eqFind, bv);
                if (r == kZeroRoot) {
                    fixedBase[bv] = off;
                    continue;
                }
                auto& rd = rootMap[r];
                rd.root = r;
                if (lo[bv] > kWideIntMin / 2) rd.rLo = std::max(rd.rLo, lo[bv] - off);
                if (hi[bv] < kWideIntMax / 2) rd.rHi = std::min(rd.rHi, hi[bv] - off);
                rd.members.emplace_back(bv, off);
            }
            std::vector<RootDomain> domains;
            bool withinBudget = true;
            std::int64_t totalCombos = 1;
            for (auto& [_, rd] : rootMap) {
                if (rd.rLo > rd.rHi) return true;
                const SolverInt128 sz = static_cast<SolverInt128>(rd.rHi) - static_cast<SolverInt128>(rd.rLo) + 1;
                if (sz <= 0 || sz > 64) { withinBudget = false; break; }
                const SolverInt128 prod = static_cast<SolverInt128>(totalCombos) * sz;
                if (prod > 512) { withinBudget = false; break; }
                totalCombos = static_cast<std::int64_t>(prod);
                domains.push_back(std::move(rd));
            }
            if (withinBudget && !domains.empty()) {
                std::vector<std::int64_t> choice(domains.size(), 0);
                auto testAllTuples = [&](auto&& self, std::size_t idx) -> bool {
                    if (idx == domains.size()) {
                        std::map<std::string, std::int64_t> val = fixedBase;
                        for (std::size_t d = 0; d < domains.size(); ++d) {
                            val[domains[d].root] = choice[d];
                            for (const auto& [m, off] : domains[d].members) {
                                val[m] = choice[d] + off;
                            }
                        }
                        for (const auto& nv : evalOrder) {
                            const auto& def = nlDefs.at(nv);
                            std::vector<std::int64_t> aVals;
                            aVals.reserve(def.args.size());
                            for (const auto& arg : def.args) {
                                SolverInt128 acc = arg.constant;
                                for (const auto& [av, k] : arg.coeffs) {
                                    const auto vit = val.find(av);
                                    if (vit == val.end()) return false;
                                    acc += static_cast<SolverInt128>(k) * static_cast<SolverInt128>(vit->second);
                                }
                                if (acc < std::numeric_limits<std::int64_t>::min() / 4 ||
                                    acc > std::numeric_limits<std::int64_t>::max() / 4) {
                                    return false;
                                }
                                aVals.push_back(static_cast<std::int64_t>(acc));
                            }
                            const auto res = evalNlConcrete(def.op, aVals);
                            if (!res) return false; // domain error / overflow => conservative SAT
                            val[nv] = *res;
                        }
                        auto subActive = active;
                        auto subLo = lo;
                        auto subHi = hi;
                        for (const auto& [v, ev] : val) {
                            if (subLo.contains(v)) {
                                if (ev < subLo[v] || ev > subHi[v]) return true;
                                subLo[v] = ev;
                                subHi[v] = ev;
                            }
                        }
                        return isPureLinearSystemUnsat(subActive, subLo, subHi);
                    }
                    for (std::int64_t x = domains[idx].rLo; x <= domains[idx].rHi; ++x) {
                        choice[idx] = x;
                        if (!self(self, idx + 1)) return false;
                    }
                    return true;
                };
                if (testAllTuples(testAllTuples, 0)) return true;
            }
        }
    }
    } // end if (!linCons.empty())

    // Check opaque atoms & symbolic relations after equality canonicalization
    // (combines affine integer equalities `eqParent` and discrete equalities `ufParent` so e.g.
    // `i#A = K and i#B = K and f(i#A) = 0 and f(i#B) > 0` proves UNSAT while staying sound when i#A != i#B).
    if ((!posOpaque.empty() && !negOpaque.empty()) || symRels.size() >= 2) {
        std::map<std::string, std::string> varToCanon;
        for (const auto& [v, _] : lo) {
            const auto [r, off] = eqFind(eqFind, v);
            if (r == kZeroRoot) {
                varToCanon[v] = std::to_string(off);
            } else if (r != v || off != 0) {
                varToCanon[v] = (off == 0) ? r : ("(" + r + "+" + std::to_string(off) + ")");
            }
        }
        for (const auto& rel : symRels) {
            if (rel.op != RelOp::Eq) continue;
            auto bindVar = [&](const ExprVal& side) {
                if (side.varName && ufParent.contains(side.canonical)) {
                    const auto r = ufFind(ufFind, side.canonical);
                    if (r != *side.varName && !varToCanon.contains(*side.varName)) {
                        varToCanon[*side.varName] = r;
                    }
                }
            };
            bindVar(rel.lhs);
            bindVar(rel.rhs);
        }
        if (!varToCanon.empty()) {
            auto canonText = [&](const std::string& text) -> std::string {
                std::string out = text;
                for (const auto& [v, rep] : varToCanon) {
                    std::size_t pos = 0;
                    while ((pos = out.find(v, pos)) != std::string::npos) {
                        const bool leftOk = (pos == 0) ||
                            !(std::isalnum(static_cast<unsigned char>(out[pos - 1])) ||
                              out[pos - 1] == '_' || out[pos - 1] == '@' || out[pos - 1] == '#');
                        const std::size_t after = pos + v.size();
                        const bool rightOk = (after >= out.size()) ||
                            !(std::isalnum(static_cast<unsigned char>(out[after])) ||
                              out[after] == '_' || out[after] == '@' || out[after] == '#');
                        if (leftOk && rightOk) {
                            out.replace(pos, v.size(), rep);
                            pos += rep.size();
                        } else {
                            pos = after;
                        }
                    }
                }
                return out;
            };
            if (!posOpaque.empty() && !negOpaque.empty()) {
                std::set<std::string> normPos;
                for (const auto& p : posOpaque) normPos.insert(canonText(p));
                for (const auto& n : negOpaque) {
                    if (normPos.contains(canonText(n))) return true;
                }
            }
            if (symRels.size() >= 2) {
                std::vector<std::tuple<std::string, RelOp, std::string>> normRels;
                normRels.reserve(symRels.size());
                for (const auto& r : symRels) {
                    auto lc = canonText(r.lhs.canonical);
                    auto rc = canonText(r.rhs.canonical);
                    if (lc <= rc) normRels.emplace_back(std::move(lc), r.op, std::move(rc));
                    else normRels.emplace_back(std::move(rc), flipRelOp(r.op), std::move(lc));
                }
                for (std::size_t i = 0; i < normRels.size(); ++i) {
                    const auto& [la, opa, ra] = normRels[i];
                    if (opa == RelOp::Ne && la == ra) return true;
                    for (std::size_t j = i + 1; j < normRels.size(); ++j) {
                        const auto& [lb, opb, rb] = normRels[j];
                        if (la != lb || ra != rb) continue;
                        if (opa == invertRelOp(opb)) return true;
                        if ((opa == RelOp::Lt && (opb == RelOp::Eq || opb == RelOp::Gt || opb == RelOp::Ge)) ||
                            (opa == RelOp::Gt && (opb == RelOp::Eq || opb == RelOp::Lt || opb == RelOp::Le)) ||
                            (opa == RelOp::Le && opb == RelOp::Gt) ||
                            (opa == RelOp::Ge && opb == RelOp::Lt) ||
                            (opa == RelOp::Eq && (opb == RelOp::Lt || opb == RelOp::Gt || opb == RelOp::Ne))) {
                            return true;
                        }
                    }
                }
            }
        }
    }

    return false;
}

inline bool isNnfUnsatRec(std::vector<CondPtr> worklist,
                          std::vector<CondPtr> atoms,
                          const VhdlEnv& env,
                          const std::map<std::string, NlDef>& nlDefs,
                          const std::map<std::string, IntRange>& extraVarRanges,
                          int& branchBudget) {
    while (!worklist.empty()) {
        auto cur = std::move(worklist.back());
        worklist.pop_back();
        if (!cur) continue;
        switch (cur->kind) {
        case CondNode::Kind::BoolConst:
            if (!cur->constVal) return true;
            break;
        case CondNode::Kind::And:
            for (const auto& c : cur->children) worklist.push_back(c);
            break;
        case CondNode::Kind::Or: {
            if (cur->children.empty()) return true;
            if (branchBudget <= 0) return false; // conservative unknown
            --branchBudget;
            for (const auto& c : cur->children) {
                auto nextWork = worklist;
                nextWork.push_back(c);
                if (!isNnfUnsatRec(std::move(nextWork), atoms, env, nlDefs, extraVarRanges, branchBudget)) {
                    return false;
                }
            }
            return true;
        }
        default:
            atoms.push_back(std::move(cur));
            break;
        }
    }
    return isConjunctionUnsat(atoms, env, nlDefs, extraVarRanges);
}

// Returns true ONLY when the formula is PROVEN unsatisfiable over `env`.
// Returns false if satisfiable OR unknown (never falsely suppresses conflicts).
inline bool isFormulaProvenUnsat(const CondPtr& formula,
                                 const VhdlEnv& env,
                                 const std::map<std::string, NlDef>& nlDefs,
                                 const std::map<std::string, IntRange>& extraVarRanges) {
    if (!formula) return false;
    const auto nnf = toNNF(formula, false);
    int budget = 256;
    return isNnfUnsatRec({nnf}, {}, env, nlDefs, extraVarRanges, budget);
}

inline bool isFormulaProvenUnsat(const CondPtr& formula, const VhdlEnv& env) {
    static const std::map<std::string, NlDef> kEmptyNl;
    static const std::map<std::string, IntRange> kEmptyRanges;
    return isFormulaProvenUnsat(formula, env, env.nlDefs ? *env.nlDefs : kEmptyNl, kEmptyRanges);
}

enum class GenKind { IfGen, CaseGen, ForGen, Block };

struct GenFrame {
    int frameId{0};
    int branchIdx{0};
    int scopeId{0};
    GenKind kind{GenKind::IfGen};
    // Effective guard for the CURRENT branch of this frame (includes negations of prior elsif/when)
    CondPtr activeGuard;
    // Prior branch raw conditions (for IfGen elsif/else and CaseGen when others)
    std::vector<CondPtr> priorRawConds;
    // CaseGen selector expression tokens (normalized)
    std::vector<NormTok> caseSelectorToks;
    // ForGen loop variable raw name & scoped var name ("var@frameId")
    std::string loopVarRaw;
    std::string loopVarScoped;
    // Signals, constants, subtypes, and dimension ranges declared locally in the current branch/frame
    std::set<std::string> localSignals;
    std::map<std::string, std::vector<NormTok>> localConstExprs;
    std::map<std::string, LocalTypedIntVar> localTypedIntVars;
    std::map<std::string, std::vector<DimRange>> localObjectDims;
    std::map<std::string, std::vector<DimRange>> localArrayTypes;
    std::map<std::string, std::string> localUnconstrainedArrayElem;
    std::map<std::string, IntRange> localIntSubtypes;

    void clearLocalDecls() {
        localSignals.clear();
        localConstExprs.clear();
        localTypedIntVars.clear();
        localObjectDims.clear();
        localArrayTypes.clear();
        localUnconstrainedArrayElem.clear();
        localIntSubtypes.clear();
    }
};

struct DimSel {
    enum class Kind { Single, Range, Unknown } kind{Kind::Unknown};
    bool descending{true}; // true = downto, false = to
    std::optional<LinExpr> leftExpr;
    std::optional<LinExpr> rightExpr;
};

struct TargetSel {
    std::vector<std::string> recordPath;
    std::vector<DimSel> dims;
    std::vector<std::string> suffixRecordPath;
    bool hasUnknownSuffix{false};
};

struct DriverSite {
    int driverId{0};
    core::SourceLocation loc;
    std::vector<GenFrame> genPath;
    TargetSel target;
};

inline ScopeLookup makeScopeLookup(const VhdlEnv& env, const std::vector<GenFrame>& genPath) {
    ScopeLookup scope{env, {}, {}, {}, {}, {}, {}, {}, 0};
    for (const auto& f : genPath) {
        if (f.kind == GenKind::ForGen && !f.loopVarRaw.empty()) {
            scope.loopVarMap[f.loopVarRaw] = f.loopVarScoped;
        }
        for (const auto& [k, v] : f.localConstExprs) {
            scope.localConstExprs[k] = v;
            scope.localTypedIntVars.erase(k);
        }
        for (const auto& [k, v] : f.localTypedIntVars) {
            scope.localTypedIntVars[k] = v;
            scope.localConstExprs.erase(k);
        }
        for (const auto& [k, v] : f.localObjectDims) {
            scope.localObjectDims[k] = v;
        }
        for (const auto& [k, v] : f.localArrayTypes) {
            scope.localArrayTypes[k] = v;
        }
        for (const auto& [k, v] : f.localUnconstrainedArrayElem) {
            scope.localUnconstrainedArrayElem[k] = v;
        }
        for (const auto& [k, v] : f.localIntSubtypes) {
            scope.localIntSubtypes[k] = v;
        }
    }
    return scope;
}

inline CondPtr parseConditionInScope(const std::vector<HdlToken>& tokens,
                                     std::size_t begin,
                                     std::size_t end,
                                     const VhdlEnv& env,
                                     const std::vector<GenFrame>& genPath) {
    const auto norm = normalizeExprTokens(tokens, begin, end);
    if (norm.empty()) return nullptr;
    const auto scope = makeScopeLookup(env, genPath);
    ExprParser parser(norm, scope);
    return parser.parseCondition();
}

inline ExprVal parseExprInScope(const std::vector<HdlToken>& tokens,
                                std::size_t begin,
                                std::size_t end,
                                const VhdlEnv& env,
                                const std::vector<GenFrame>& genPath) {
    const auto norm = normalizeExprTokens(tokens, begin, end);
    if (norm.empty()) return ExprVal{};
    const auto scope = makeScopeLookup(env, genPath);
    ExprParser parser(norm, scope);
    return parser.parseValueExpr();
}

// Resolve `<ident> ' range [(k)]` or `<ident> ' reverse_range [(k)]` in the given scope.
inline std::optional<DimRange> resolveRangeAttrInScope(const std::vector<HdlToken>& tokens,
                                                       std::size_t begin,
                                                       std::size_t end,
                                                       const VhdlEnv& env,
                                                       const std::vector<GenFrame>& genPath) {
    if (begin + 2 >= end) return std::nullopt;
    if (tokens[begin].kind != HdlTokenKind::Identifier) return std::nullopt;
    if (tokens[begin + 1].text != "'") return std::nullopt;
    const auto attr = toLower(tokens[begin + 2].text);
    if (attr != "range" && attr != "reverse_range") return std::nullopt;
    std::size_t dimIdx = 0;
    if (begin + 3 == end) {
        dimIdx = 0;
    } else if (begin + 6 == end && tokens[begin + 3].text == "(" && tokens[begin + 5].text == ")") {
        const auto dVal = parseDecimalDigits(tokens[begin + 4].text, 10);
        if (!dVal || *dVal < 1) return std::nullopt;
        dimIdx = static_cast<std::size_t>(*dVal - 1);
    } else {
        return std::nullopt;
    }
    const auto scope = makeScopeLookup(env, genPath);
    const auto* dims = scope.findObjectDims(toLower(tokens[begin].text));
    if (!dims || dimIdx >= dims->size()) return std::nullopt;
    DimRange dr = (*dims)[dimIdx];
    if (attr == "reverse_range") {
        dr.descending = !dr.descending;
        std::swap(dr.left, dr.right);
    }
    return dr;
}

inline CondPtr makeRangeMembershipCond(const std::string& bitVar, const DimSel& dim) {
    if (dim.kind == DimSel::Kind::Unknown) return CondNode::makeConst(true);
    ExprVal bitExpr;
    bitExpr.isIntTyped = true;
    bitExpr.varName = bitVar;
    bitExpr.lin = LinExpr::fromVar(bitVar);
    bitExpr.canonical = bitVar;

    auto makeLinVal = [](const LinExpr& e) {
        ExprVal v;
        v.isIntTyped = true;
        v.lin = e;
        v.canonical = e.canonical();
        return v;
    };

    if (dim.kind == DimSel::Kind::Single) {
        if (!dim.leftExpr) return CondNode::makeConst(true);
        return CondNode::makeRel(RelOp::Eq, bitExpr, makeLinVal(*dim.leftExpr));
    }
    // Range: preserve each bound independently (sound one-sided bounds when one end is unknown!)
    const auto& loLin = dim.descending ? dim.rightExpr : dim.leftExpr;
    const auto& hiLin = dim.descending ? dim.leftExpr : dim.rightExpr;
    std::vector<CondPtr> parts;
    if (loLin) parts.push_back(CondNode::makeRel(RelOp::Ge, bitExpr, makeLinVal(*loLin)));
    if (hiLin) parts.push_back(CondNode::makeRel(RelOp::Le, bitExpr, makeLinVal(*hiLin)));
    if (parts.empty()) return CondNode::makeConst(true);
    return CondNode::makeAnd(std::move(parts));
}

// Recursively rename variables (and $nl term definitions) for independent A/B for-generate instances.
struct SiteRenamer {
    const std::map<std::string, std::string>& varMap;
    const std::map<std::string, NlDef>& srcNl;
    std::map<std::string, NlDef>& dstNl;

    std::string renameVar(const std::string& v) {
        if (const auto it = varMap.find(v); it != varMap.end()) {
            return it->second;
        }
        if (const auto it = srcNl.find(v); it != srcNl.end()) {
            NlDef nd;
            nd.op = it->second.op;
            nd.tag = it->second.tag;
            nd.intRange = it->second.intRange;
            nd.args.reserve(it->second.args.size());
            for (const auto& a : it->second.args) {
                nd.args.push_back(renameLin(a));
            }
            if (nd.op == NlOp::Mul && nd.args.size() == 2 &&
                nd.args[0].canonical() > nd.args[1].canonical()) {
                std::swap(nd.args[0], nd.args[1]);
            }
            const auto newName = makeNlVarName(nd.op, nd.tag, nd.args);
            dstNl.try_emplace(newName, std::move(nd));
            return newName;
        }
        return v;
    }

    LinExpr renameLin(const LinExpr& e) {
        LinExpr out;
        out.constant = e.constant;
        for (const auto& [v, k] : e.coeffs) {
            const auto nv = renameVar(v);
            out.coeffs[nv] += k;
            if (out.coeffs[nv] == 0) out.coeffs.erase(nv);
        }
        return out;
    }

    std::string renameOpaqueText(const std::string& text) const {
        if (varMap.empty()) return text;
        std::string out = text;
        for (const auto& [oldV, newV] : varMap) {
            std::size_t pos = 0;
            while ((pos = out.find(oldV, pos)) != std::string::npos) {
                const bool leftOk = (pos == 0) ||
                    !(std::isalnum(static_cast<unsigned char>(out[pos - 1])) ||
                      out[pos - 1] == '_' || out[pos - 1] == '@' || out[pos - 1] == '#');
                const std::size_t after = pos + oldV.size();
                const bool rightOk = (after >= out.size()) ||
                    !(std::isalnum(static_cast<unsigned char>(out[after])) ||
                      out[after] == '_' || out[after] == '@' || out[after] == '#');
                if (leftOk && rightOk) {
                    out.replace(pos, oldV.size(), newV);
                    pos += newV.size();
                } else {
                    pos = after;
                }
            }
        }
        return out;
    }

    ExprVal renameExpr(const ExprVal& e) {
        ExprVal out = e;
        if (out.lin) {
            out.lin = renameLin(*out.lin);
            out.canonical = out.lin->canonical();
        } else {
            out.canonical = renameOpaqueText(out.canonical);
        }
        if (out.varName) {
            out.varName = renameVar(*out.varName);
        }
        if (out.boolFormula) {
            out.boolFormula = renameCond(out.boolFormula);
        }
        return out;
    }

    CondPtr renameCond(const CondPtr& c) {
        if (!c) return nullptr;
        switch (c->kind) {
        case CondNode::Kind::BoolConst:
            return c;
        case CondNode::Kind::BoolVar:
            return CondNode::makeBoolVar(renameVar(c->text));
        case CondNode::Kind::Opaque:
            return CondNode::makeOpaque(renameOpaqueText(c->text));
        case CondNode::Kind::Rel:
            return CondNode::makeRel(c->relOp, renameExpr(c->lhs), renameExpr(c->rhs));
        case CondNode::Kind::Not:
            return CondNode::makeNot(renameCond(c->children.front()));
        case CondNode::Kind::And: {
            std::vector<CondPtr> ch;
            ch.reserve(c->children.size());
            for (const auto& s : c->children) ch.push_back(renameCond(s));
            return CondNode::makeAnd(std::move(ch));
        }
        case CondNode::Kind::Or: {
            std::vector<CondPtr> ch;
            ch.reserve(c->children.size());
            for (const auto& s : c->children) ch.push_back(renameCond(s));
            return CondNode::makeOr(std::move(ch));
        }
        case CondNode::Kind::Xor:
            return CondNode::makeXor(renameCond(c->children[0]), renameCond(c->children[1]));
        }
        return c;
    }

    DimSel renameDim(const DimSel& d) {
        DimSel out = d;
        if (out.leftExpr) out.leftExpr = renameLin(*out.leftExpr);
        if (out.rightExpr) out.rightExpr = renameLin(*out.rightExpr);
        return out;
    }
};

// Returns true if two distinct driver sites for the same scoped signal MAY conflict
// under some valid generic assignment, some pair of loop iterations, and some common bit index.
// Returns false ONLY when proven disjoint (mutually exclusive guards OR disjoint target bits/fields).
inline bool driverSitesMayConflict(const DriverSite& a,
                                   const DriverSite& b,
                                   const VhdlEnv& env,
                                   int signalScopeId = 0) {
    // Locate the declaring scope frame in each path (if signal is local to a generate/block).
    // For-generate frames AT OR OUTSIDE the signal's declaring scope are part of the signal's
    // instance identity (A and B touch the same physical signal instance iff those outer loop vars
    // are equal). For-generate frames STRICTLY INSIDE the signal's declaring scope generate
    // concurrent drivers across iterations, so their loop variables MUST be independent (#A vs #B)!
    auto findDeclIdx = [&](const std::vector<GenFrame>& path) -> int {
        if (signalScopeId <= 0) return -1;
        for (std::size_t i = 0; i < path.size(); ++i) {
            if (path[i].scopeId == signalScopeId) return static_cast<int>(i);
        }
        return -1;
    };
    const int declIdxA = findDeclIdx(a.genPath);
    const int declIdxB = findDeclIdx(b.genPath);

    // 1. Same generate frame, different branch (if/elsif/else or case when):
    // Proven disjoint ONLY when no for-generate frame sits strictly between the signal's
    // declaring scope and that if/case frame (otherwise different iterations can take different branches!).
    for (std::size_t ia = 0; ia < a.genPath.size(); ++ia) {
        const auto& fa = a.genPath[ia];
        for (std::size_t ib = 0; ib < b.genPath.size(); ++ib) {
            const auto& fb = b.genPath[ib];
            if (fa.frameId == fb.frameId && fa.branchIdx != fb.branchIdx) {
                bool hasSplitForAbove = false;
                for (std::size_t k = static_cast<std::size_t>(declIdxA + 1); k < ia; ++k) {
                    if (a.genPath[k].kind == GenKind::ForGen) { hasSplitForAbove = true; break; }
                }
                if (!hasSplitForAbove) {
                    for (std::size_t k = static_cast<std::size_t>(declIdxB + 1); k < ib; ++k) {
                        if (b.genPath[k].kind == GenKind::ForGen) { hasSplitForAbove = true; break; }
                    }
                }
                if (!hasSplitForAbove) return false;
            }
        }
    }

    // 2. Record field path disjointness (e.g. rec.a vs rec.b, or arr(1).set vs arr(1).addr)
    const std::size_t sharedRec = std::min(a.target.recordPath.size(), b.target.recordPath.size());
    for (std::size_t i = 0; i < sharedRec; ++i) {
        if (a.target.recordPath[i] != b.target.recordPath[i]) {
            return false;
        }
    }
    if (a.target.recordPath.size() == b.target.recordPath.size() &&
        a.target.dims.size() == b.target.dims.size()) {
        const std::size_t sharedSuffix =
            std::min(a.target.suffixRecordPath.size(), b.target.suffixRecordPath.size());
        for (std::size_t i = 0; i < sharedSuffix; ++i) {
            if (a.target.suffixRecordPath[i] != b.target.suffixRecordPath[i]) {
                return false;
            }
        }
    }

    // 3. Build independent #A / #B variable renaming maps for for-generate frames strictly inside signalScopeId
    std::map<std::string, std::string> renameA;
    std::map<std::string, std::string> renameB;
    std::map<std::string, IntRange> extraVarRanges;
    auto collectSiteInfo = [&](const std::vector<GenFrame>& path,
                               int declIdx,
                               const char* suffix,
                               std::map<std::string, std::string>& rmap) {
        for (std::size_t i = 0; i < path.size(); ++i) {
            const auto& f = path[i];
            const bool insideDecl = static_cast<int>(i) > declIdx;
            if (insideDecl && f.kind == GenKind::ForGen && !f.loopVarScoped.empty()) {
                rmap[f.loopVarScoped] = f.loopVarScoped + suffix;
            }
            for (const auto& [_, tv] : f.localTypedIntVars) {
                if (tv.enclosingLoopVars.empty()) {
                    extraVarRanges[tv.scopedName] = tv.range;
                }
            }
        }
    };
    collectSiteInfo(a.genPath, declIdxA, "#A", renameA);
    collectSiteInfo(b.genPath, declIdxB, "#B", renameB);

    static const std::map<std::string, NlDef> kEmptyNl;
    const auto& baseNl = env.nlDefs ? *env.nlDefs : kEmptyNl;
    std::map<std::string, NlDef> workNlDefs;
    SiteRenamer renA{renameA, baseNl, workNlDefs};
    SiteRenamer renB{renameB, baseNl, workNlDefs};

    // 4. Build joint satisfiability formula: G_A(#A) AND G_B(#B) AND (bit overlap on shared dims)
    std::vector<CondPtr> conjuncts;
    for (const auto& fa : a.genPath) {
        if (fa.activeGuard) conjuncts.push_back(renA.renameCond(fa.activeGuard));
    }
    for (const auto& fb : b.genPath) {
        if (fb.activeGuard) conjuncts.push_back(renB.renameCond(fb.activeGuard));
    }

    // Only compare bit/slice dimensions when targeting the same record level
    if (a.target.recordPath.size() == b.target.recordPath.size() &&
        !a.target.hasUnknownSuffix && !b.target.hasUnknownSuffix) {
        const std::size_t sharedDims = std::min(a.target.dims.size(), b.target.dims.size());
        for (std::size_t d = 0; d < sharedDims; ++d) {
            const std::string bitVar = "$bit_" + std::to_string(d);
            conjuncts.push_back(makeRangeMembershipCond(bitVar, renA.renameDim(a.target.dims[d])));
            conjuncts.push_back(makeRangeMembershipCond(bitVar, renB.renameDim(b.target.dims[d])));
        }
    }

    if (conjuncts.empty()) return true;
    const auto joint = CondNode::makeAnd(std::move(conjuncts));
    return !isFormulaProvenUnsat(joint, env, workNlDefs, extraVarRanges);
}

// Parse a VHDL LHS target selection (optional .field chains and (idx / slice) dimensions)
inline TargetSel parseTargetSel(const std::vector<HdlToken>& tokens,
                                std::size_t startAfterName,
                                std::size_t limit,
                                const VhdlEnv& env,
                                const std::vector<GenFrame>& genPath) {
    TargetSel sel;
    std::size_t pos = startAfterName;
    while (pos < limit) {
        if (tokens[pos].text == "." && pos + 1 < limit &&
            tokens[pos + 1].kind == HdlTokenKind::Identifier) {
            if (!sel.dims.empty()) {
                sel.suffixRecordPath.push_back(toLower(tokens[pos + 1].text));
            } else {
                sel.recordPath.push_back(toLower(tokens[pos + 1].text));
            }
            pos += 2;
            continue;
        }
        if (tokens[pos].text == "(") {
            if (!sel.suffixRecordPath.empty()) {
                sel.hasUnknownSuffix = true;
                break;
            }
            int depth = 1;
            std::size_t close = pos + 1;
            while (close < limit && depth > 0) {
                if (tokens[close].text == "(") ++depth;
                else if (tokens[close].text == ")") --depth;
                ++close;
            }
            if (depth != 0) {
                sel.hasUnknownSuffix = true;
                break;
            }
            const std::size_t innerBegin = pos + 1;
            const std::size_t innerEnd = close - 1;
            // Split comma-separated dimensions inside `(...)` at depth 0
            std::size_t dimStart = innerBegin;
            int d = 0;
            for (std::size_t k = innerBegin; k <= innerEnd; ++k) {
                if (k < innerEnd) {
                    if (tokens[k].text == "(") { ++d; continue; }
                    if (tokens[k].text == ")") { --d; continue; }
                    if (!(tokens[k].text == "," && d == 0)) continue;
                }
                const std::size_t dimEnd = k;
                // Check for `<obj>'range` or `<obj>'reverse_range`
                DimSel dim;
                if (const auto ra = resolveRangeAttrInScope(tokens, dimStart, dimEnd, env, genPath)) {
                    if (ra->left || ra->right) {
                        dim.kind = DimSel::Kind::Range;
                        dim.descending = ra->descending;
                        dim.leftExpr = ra->left;
                        dim.rightExpr = ra->right;
                    }
                    sel.dims.push_back(std::move(dim));
                    dimStart = k + 1;
                    continue;
                }
                // Look for top-level `downto` or `to`
                std::optional<std::size_t> dirPos;
                bool descending = true;
                int dd = 0;
                for (std::size_t m = dimStart; m < dimEnd; ++m) {
                    if (tokens[m].text == "(") { ++dd; continue; }
                    if (tokens[m].text == ")") { --dd; continue; }
                    if (dd == 0 && (iequals(tokens[m].text, "downto") || iequals(tokens[m].text, "to"))) {
                        dirPos = m;
                        descending = iequals(tokens[m].text, "downto");
                        break;
                    }
                }
                if (dirPos) {
                    const auto lv = parseExprInScope(tokens, dimStart, *dirPos, env, genPath);
                    const auto rv = parseExprInScope(tokens, *dirPos + 1, dimEnd, env, genPath);
                    const bool hasL = lv.lin.has_value() && !lv.isRealTyped;
                    const bool hasR = rv.lin.has_value() && !rv.isRealTyped;
                    if (hasL || hasR) {
                        dim.kind = DimSel::Kind::Range;
                        dim.descending = descending;
                        if (hasL) dim.leftExpr = lv.lin;
                        if (hasR) dim.rightExpr = rv.lin;
                    } else {
                        dim.kind = DimSel::Kind::Unknown;
                    }
                } else {
                    const auto iv = parseExprInScope(tokens, dimStart, dimEnd, env, genPath);
                    if (iv.lin && !iv.isRealTyped) {
                        dim.kind = DimSel::Kind::Single;
                        dim.leftExpr = iv.lin;
                    } else {
                        dim.kind = DimSel::Kind::Unknown;
                    }
                }
                sel.dims.push_back(std::move(dim));
                dimStart = k + 1;
            }
            pos = close;
            continue;
        }
        sel.hasUnknownSuffix = true;
        break;
    }
    return sel;
}

// Parse subtype/type range clause in the given scope: `[integer|natural|positive|<subtype>] [range <lo> to/downto <hi>]`
inline std::optional<VarInfo> parseVhdlTypeInfoInScope(const std::vector<HdlToken>& tokens,
                                                       std::size_t begin,
                                                       std::size_t end,
                                                       const VhdlEnv& env,
                                                       const std::vector<GenFrame>& genPath) {
    if (begin >= end) return std::nullopt;
    const auto base = toLower(tokens[begin].text);
    const auto scope = makeScopeLookup(env, genPath);
    VarInfo info;
    if (base == "boolean") {
        info.kind = VarKind::Boolean;
        return info;
    }
    if (base == "bit") {
        info.kind = VarKind::Bit;
        return info;
    }
    if (base == "real") {
        info.kind = VarKind::Real;
        return info;
    }
    if (env.enumTypes.contains(base)) {
        info.kind = VarKind::Enum;
        info.enumType = base;
        return info;
    }

    std::optional<IntRange> baseRange;
    if (base == "integer") {
        baseRange = IntRange{kDefaultIntMin, kDefaultIntMax};
    } else if (base == "natural") {
        baseRange = IntRange{0, kDefaultIntMax};
    } else if (base == "positive") {
        baseRange = IntRange{1, kDefaultIntMax};
    } else if (const auto sub = scope.findIntSubtype(base)) {
        baseRange = *sub;
    }

    // Check for explicit `range <a_expr> to/downto <b_expr>`
    std::optional<std::size_t> rangeKw;
    for (std::size_t k = begin; k < end; ++k) {
        if (iequals(tokens[k].text, "range")) {
            rangeKw = k;
            break;
        }
    }
    if (rangeKw) {
        std::optional<std::size_t> dirPos;
        bool descending = false;
        int d = 0;
        for (std::size_t k = *rangeKw + 1; k < end; ++k) {
            if (tokens[k].text == "(") { ++d; continue; }
            if (tokens[k].text == ")") { --d; continue; }
            if (d == 0 && (iequals(tokens[k].text, "to") || iequals(tokens[k].text, "downto"))) {
                dirPos = k;
                descending = iequals(tokens[k].text, "downto");
                break;
            }
        }
        if (dirPos && baseRange) {
            const auto lv = parseExprInScope(tokens, *rangeKw + 1, *dirPos, env, genPath);
            const auto rv = parseExprInScope(tokens, *dirPos + 1, end, env, genPath);
            if (lv.lin && lv.lin->isConst() && rv.lin && rv.lin->isConst()) {
                const auto loVal = descending ? rv.lin->constant : lv.lin->constant;
                const auto hiVal = descending ? lv.lin->constant : rv.lin->constant;
                info.kind = VarKind::Integer;
                info.intRange = IntRange{loVal, hiVal};
                return info;
            }
        }
    }

    if (baseRange) {
        info.kind = VarKind::Integer;
        info.intRange = *baseRange;
        return info;
    }
    info.kind = VarKind::Symbolic;
    return info;
}

inline std::optional<VarInfo> parseVhdlTypeInfo(const std::vector<HdlToken>& tokens,
                                                std::size_t begin,
                                                std::size_t end,
                                                const VhdlEnv& env) {
    return parseVhdlTypeInfoInScope(tokens, begin, end, env, {});
}

// Parse a list of array dimension constraints inside `(...)` (e.g. `(0 to N-1)` or `(0 to 3, 7 downto 0)`).
inline std::vector<DimRange> parseParenDimListInScope(const std::vector<HdlToken>& tokens,
                                                      std::size_t innerBegin,
                                                      std::size_t innerEnd,
                                                      const VhdlEnv& env,
                                                      const std::vector<GenFrame>& genPath,
                                                      bool& hasBox) {
    std::vector<DimRange> dims;
    hasBox = false;
    std::size_t segStart = innerBegin;
    int d = 0;
    for (std::size_t k = innerBegin; k <= innerEnd; ++k) {
        if (k < innerEnd) {
            if (tokens[k].text == "(") { ++d; continue; }
            if (tokens[k].text == ")") { --d; continue; }
            if (!(tokens[k].text == "," && d == 0)) continue;
        }
        const std::size_t segEnd = k;
        // Detect unconstrained `<>`
        for (std::size_t m = segStart; m + 1 < segEnd; ++m) {
            if (tokens[m].text == "<" && tokens[m + 1].text == ">") {
                hasBox = true;
                return {};
            }
        }
        if (const auto ra = resolveRangeAttrInScope(tokens, segStart, segEnd, env, genPath)) {
            dims.push_back(*ra);
            segStart = k + 1;
            continue;
        }
        // Skip optional `<index_type> range` prefix
        std::size_t rangeStart = segStart;
        int rd = 0;
        for (std::size_t m = segStart; m < segEnd; ++m) {
            if (tokens[m].text == "(") { ++rd; continue; }
            if (tokens[m].text == ")") { --rd; continue; }
            if (rd == 0 && iequals(tokens[m].text, "range")) {
                rangeStart = m + 1;
                break;
            }
        }
        std::optional<std::size_t> dirPos;
        bool descending = true;
        int dd = 0;
        for (std::size_t m = rangeStart; m < segEnd; ++m) {
            if (tokens[m].text == "(") { ++dd; continue; }
            if (tokens[m].text == ")") { --dd; continue; }
            if (dd == 0 && (iequals(tokens[m].text, "downto") || iequals(tokens[m].text, "to"))) {
                dirPos = m;
                descending = iequals(tokens[m].text, "downto");
                break;
            }
        }
        DimRange dr;
        if (dirPos) {
            dr.descending = descending;
            const auto lv = parseExprInScope(tokens, rangeStart, *dirPos, env, genPath);
            const auto rv = parseExprInScope(tokens, *dirPos + 1, segEnd, env, genPath);
            if (lv.lin && !lv.isRealTyped) dr.left = lv.lin;
            if (rv.lin && !rv.isRealTyped) dr.right = rv.lin;
        }
        dims.push_back(std::move(dr));
        segStart = k + 1;
    }
    return dims;
}

// Parse array dimensions of a VHDL type specification (signal/port/subtype/array type).
inline std::vector<DimRange> parseTypeSpecDimsInScope(const std::vector<HdlToken>& tokens,
                                                      std::size_t begin,
                                                      std::size_t end,
                                                      const VhdlEnv& env,
                                                      const std::vector<GenFrame>& genPath,
                                                      bool* outIsUnconstrained = nullptr,
                                                      std::string* outElemType = nullptr) {
    if (outIsUnconstrained) *outIsUnconstrained = false;
    if (outElemType) outElemType->clear();
    if (begin >= end) return {};
    // Strip optional port mode keyword
    if (iequals(tokens[begin].text, "in") || iequals(tokens[begin].text, "out") ||
        iequals(tokens[begin].text, "inout") || iequals(tokens[begin].text, "buffer") ||
        iequals(tokens[begin].text, "linkage")) {
        ++begin;
    }
    if (begin >= end) return {};
    const auto scope = makeScopeLookup(env, genPath);

    // `<obj>'subtype`
    if (begin + 2 < end && tokens[begin].kind == HdlTokenKind::Identifier &&
        tokens[begin + 1].text == "'" && iequals(tokens[begin + 2].text, "subtype")) {
        if (const auto* d = scope.findObjectDims(toLower(tokens[begin].text))) {
            return *d;
        }
        return {};
    }

    // `array (...) of <elemTypeSpec>`
    if (iequals(tokens[begin].text, "array") && begin + 1 < end && tokens[begin + 1].text == "(") {
        int depth = 1;
        std::size_t close = begin + 2;
        while (close < end && depth > 0) {
            if (tokens[close].text == "(") ++depth;
            else if (tokens[close].text == ")") --depth;
            ++close;
        }
        if (depth != 0 || close >= end || !iequals(tokens[close].text, "of")) return {};
        bool hasBox = false;
        auto outerDims = parseParenDimListInScope(tokens, begin + 2, close - 1, env, genPath, hasBox);
        const std::size_t elemBegin = close + 1;
        if (hasBox) {
            if (outIsUnconstrained) *outIsUnconstrained = true;
            if (outElemType && elemBegin < end && tokens[elemBegin].kind == HdlTokenKind::Identifier) {
                *outElemType = toLower(tokens[elemBegin].text);
            }
            return {};
        }
        auto elemDims = parseTypeSpecDimsInScope(tokens, elemBegin, end, env, genPath);
        for (auto& ed : elemDims) outerDims.push_back(std::move(ed));
        return outerDims;
    }

    if (tokens[begin].kind != HdlTokenKind::Identifier) return {};
    // Skip optional package prefix `pkg.type_name`
    std::size_t typePos = begin;
    while (typePos + 2 < end && tokens[typePos + 1].text == "." &&
           tokens[typePos + 2].kind == HdlTokenKind::Identifier) {
        typePos += 2;
    }
    const auto typeName = toLower(tokens[typePos].text);

    // `<typeName>(<dims>)`
    if (typePos + 1 < end && tokens[typePos + 1].text == "(") {
        int depth = 1;
        std::size_t close = typePos + 2;
        while (close < end && depth > 0) {
            if (tokens[close].text == "(") ++depth;
            else if (tokens[close].text == ")") --depth;
            ++close;
        }
        if (depth != 0) return {};
        bool hasBox = false;
        auto dims = parseParenDimListInScope(tokens, typePos + 2, close - 1, env, genPath, hasBox);
        if (hasBox) return {};
        // Also support chained constraint `t_mat(0 to 3)(7 downto 0)`
        if (close < end && tokens[close].text == "(") {
            int d2 = 1;
            std::size_t c2 = close + 1;
            while (c2 < end && d2 > 0) {
                if (tokens[c2].text == "(") ++d2;
                else if (tokens[c2].text == ")") --d2;
                ++c2;
            }
            if (d2 == 0) {
                bool box2 = false;
                auto inner = parseParenDimListInScope(tokens, close + 1, c2 - 1, env, genPath, box2);
                if (!box2) {
                    for (auto& id : inner) dims.push_back(std::move(id));
                }
            }
        } else if (const auto elem = scope.findUnconstrainedElem(typeName)) {
            if (const auto* elemDims = scope.findArrayType(*elem)) {
                for (const auto& ed : *elemDims) dims.push_back(ed);
            }
        }
        return dims;
    }

    // Known constrained array type / subtype
    if (const auto* td = scope.findArrayType(typeName)) {
        return *td;
    }
    return {};
}

inline void registerConstantDecl(const std::vector<HdlToken>& tokens,
                                 std::size_t nameBegin,
                                 std::size_t colonPos,
                                 std::size_t typeEnd,
                                 std::size_t exprBegin,
                                 std::size_t exprEnd,
                                 VhdlEnv& env) {
    if (exprBegin >= exprEnd) return;
    const auto norm = normalizeExprTokens(tokens, exprBegin, exprEnd);
    if (norm.empty()) return;
    const auto val = parseExprInScope(tokens, exprBegin, exprEnd, env, {});
    const auto typeInfo = (colonPos + 1 < typeEnd)
        ? parseVhdlTypeInfo(tokens, colonPos + 1, typeEnd, env)
        : std::nullopt;
    const auto typeDims = (colonPos + 1 < typeEnd)
        ? parseTypeSpecDimsInScope(tokens, colonPos + 1, typeEnd, env, {})
        : std::vector<DimRange>{};

    for (std::size_t n = nameBegin; n < colonPos; ++n) {
        if (tokens[n].kind != HdlTokenKind::Identifier) continue;
        const auto key = toLower(tokens[n].text);
        if (key == "constant") continue;
        if (!typeDims.empty()) {
            env.objectDims[key] = typeDims;
        }
        // Never overwrite an entity generic with a constant default
        if (env.vars.contains(key)) continue;
        if (val.isIntTyped && val.lin && val.lin->isConst()) {
            env.constInts[key] = val.lin->constant;
        } else if (val.isBoolTyped && val.boolConst) {
            env.constBools[key] = *val.boolConst;
        } else if (val.isKnownLiteral && !val.canonical.empty()) {
            env.constLits[key] = val.canonical;
        } else if (val.lin || val.boolFormula) {
            env.aliasExprs[key] = norm;
        } else if (typeInfo && typeInfo->kind == VarKind::Integer && typeInfo->intRange) {
            // Opaque-RHS typed integer constant (e.g. `constant pmp_lsb_c : natural := fn(...);`):
            // preserve its symbolic integer identity and declared range!
            env.vars[key] = *typeInfo;
        } else {
            env.aliasExprs[key] = norm;
        }
    }
}

// Build complete VhdlEnv for a given entity + architecture declarative part
inline VhdlEnv buildVhdlGenEnv(const std::vector<HdlToken>& tokens,
                               std::size_t architecture,
                               std::size_t body,
                               std::string_view unitName,
                               const std::set<std::string>& declaredSignals) {
    VhdlEnv env;
    env.declaredSignals = declaredSignals;

    // Helper: scan type/subtype/signal/constant declarations in a declarative span `[scanBegin, scanEnd)`
    auto scanDecls = [&](std::size_t scanBegin, std::size_t scanEnd) {
        int parenDepth = 0;
        for (std::size_t i = scanBegin; i < scanEnd; ++i) {
            if (tokens[i].text == "(") { ++parenDepth; continue; }
            if (tokens[i].text == ")") { if (parenDepth > 0) --parenDepth; continue; }
            if (parenDepth != 0) continue;

            // `type <name> is ...;`
            if (iequals(tokens[i].text, "type") && i + 3 < scanEnd &&
                tokens[i + 1].kind == HdlTokenKind::Identifier &&
                iequals(tokens[i + 2].text, "is")) {
                const auto typeName = toLower(tokens[i + 1].text);
                if (tokens[i + 3].text == "(") {
                    std::size_t close = i + 4;
                    std::vector<std::string> lits;
                    bool validEnum = true;
                    while (close < scanEnd && tokens[close].text != ")") {
                        if (tokens[close].text == ",") { ++close; continue; }
                        if (tokens[close].kind == HdlTokenKind::Identifier) {
                            lits.push_back(toLower(tokens[close].text));
                            ++close;
                        } else if (tokens[close].text == "'" && close + 1 < scanEnd &&
                                   tokens[close + 1].text.size() == 2 && tokens[close + 1].text[1] == '\'') {
                            lits.push_back("'" + tokens[close + 1].text);
                            close += 2;
                        } else if (tokens[close].text == "'" && close + 2 < scanEnd &&
                                   tokens[close + 1].text.size() == 1 && tokens[close + 2].text == "'") {
                            lits.push_back("'" + tokens[close + 1].text + "'");
                            close += 3;
                        } else {
                            validEnum = false;
                            break;
                        }
                    }
                    if (validEnum && close < scanEnd && tokens[close].text == ")" && !lits.empty()) {
                        for (const auto& l : lits) env.enumLiterals.insert(l);
                        env.enumTypes[typeName] = std::move(lits);
                        i = close;
                        continue;
                    }
                } else if (iequals(tokens[i + 3].text, "array")) {
                    std::size_t semi = i + 3;
                    while (semi < scanEnd && tokens[semi].text != ";") ++semi;
                    if (semi < scanEnd) {
                        bool isUncon = false;
                        std::string elemType;
                        auto dims = parseTypeSpecDimsInScope(
                            tokens, i + 3, semi, env, {}, &isUncon, &elemType);
                        if (isUncon && !elemType.empty()) {
                            env.unconstrainedArrayElem[typeName] = elemType;
                        } else if (!dims.empty()) {
                            env.arrayTypes[typeName] = std::move(dims);
                        }
                        i = semi;
                        continue;
                    }
                }
            }

            // `subtype <name> is <base> [range ... | (...)];`
            if (iequals(tokens[i].text, "subtype") && i + 3 < scanEnd &&
                tokens[i + 1].kind == HdlTokenKind::Identifier &&
                iequals(tokens[i + 2].text, "is")) {
                std::size_t semi = i + 3;
                while (semi < scanEnd && tokens[semi].text != ";") ++semi;
                if (semi < scanEnd) {
                    const auto subName = toLower(tokens[i + 1].text);
                    const auto info = parseVhdlTypeInfo(tokens, i + 3, semi, env);
                    if (info && info->kind == VarKind::Integer && info->intRange) {
                        env.intSubtypes[subName] = *info->intRange;
                    }
                    auto dims = parseTypeSpecDimsInScope(tokens, i + 3, semi, env, {});
                    if (!dims.empty()) {
                        env.arrayTypes[subName] = std::move(dims);
                    }
                    i = semi;
                    continue;
                }
            }

            // `signal <names> : <typeSpec> [:= ...];`
            if (iequals(tokens[i].text, "signal")) {
                std::size_t semi = i + 1;
                std::optional<std::size_t> colonPos;
                std::size_t typeEnd = scanEnd;
                int d = 0;
                while (semi < scanEnd && tokens[semi].text != ";") {
                    if (tokens[semi].text == "(") ++d;
                    else if (tokens[semi].text == ")") { if (d > 0) --d; }
                    else if (d == 0 && tokens[semi].text == ":") {
                        if (semi + 1 < scanEnd && tokens[semi + 1].text == "=") {
                            if (typeEnd == scanEnd) typeEnd = semi;
                            ++semi;
                        } else if (!colonPos) {
                            colonPos = semi;
                        }
                    } else if (d == 0 && tokens[semi].text == ":=" && typeEnd == scanEnd) {
                        typeEnd = semi;
                    }
                    ++semi;
                }
                if (typeEnd == scanEnd) typeEnd = semi;
                if (colonPos && *colonPos + 1 < typeEnd) {
                    auto dims = parseTypeSpecDimsInScope(tokens, *colonPos + 1, typeEnd, env, {});
                    if (!dims.empty()) {
                        for (std::size_t n = i + 1; n < *colonPos; ++n) {
                            if (tokens[n].kind == HdlTokenKind::Identifier) {
                                env.objectDims[toLower(tokens[n].text)] = dims;
                            }
                        }
                    }
                }
                i = semi;
                continue;
            }

            // `constant <names> : <type> := <expr>;`
            if (iequals(tokens[i].text, "constant")) {
                std::size_t semi = i + 1;
                std::optional<std::size_t> colonPos;
                std::optional<std::size_t> assignOpPos;
                std::optional<std::size_t> assignExprBegin;
                int d = 0;
                while (semi < scanEnd && tokens[semi].text != ";") {
                    if (tokens[semi].text == "(") ++d;
                    else if (tokens[semi].text == ")") { if (d > 0) --d; }
                    else if (d == 0 && tokens[semi].text == ":") {
                        if (semi + 1 < scanEnd && tokens[semi + 1].text == "=") {
                            if (!assignExprBegin) {
                                assignOpPos = semi;
                                assignExprBegin = semi + 2;
                            }
                            ++semi;
                        } else if (!colonPos) {
                            colonPos = semi;
                        }
                    } else if (d == 0 && tokens[semi].text == ":=" && !assignExprBegin) {
                        assignOpPos = semi;
                        assignExprBegin = semi + 1;
                    }
                    ++semi;
                }
                if (colonPos && assignOpPos && assignExprBegin && *assignExprBegin < semi) {
                    registerConstantDecl(
                        tokens, i + 1, *colonPos, *assignOpPos, *assignExprBegin, semi, env);
                }
                i = semi;
                continue;
            }
        }
    };

    // 1. Scan any package declarations in the same file before this architecture
    for (std::size_t p = 0; p + 2 < architecture; ++p) {
        if (!iequals(tokens[p].text, "package")) continue;
        if (iequals(tokens[p + 1].text, "body")) continue;
        if (!iequals(tokens[p + 2].text, "is")) continue;
        std::size_t pEnd = p + 3;
        while (pEnd + 1 < architecture &&
               !(iequals(tokens[pEnd].text, "end") &&
                 (iequals(tokens[pEnd + 1].text, "package") ||
                  iequals(tokens[pEnd + 1].text, tokens[p + 1].text) ||
                  tokens[pEnd + 1].text == ";"))) {
            ++pEnd;
        }
        scanDecls(p + 3, pEnd);
        p = pEnd;
    }

    // 2. Scan entity `generic(...)` and `port(...)` for `unitName`
    for (std::size_t e = 0; e + 2 < tokens.size(); ++e) {
        if (!iequals(tokens[e].text, "entity") ||
            !iequals(tokens[e + 1].text, unitName) ||
            !iequals(tokens[e + 2].text, "is")) {
            continue;
        }
        std::size_t eEnd = e + 3;
        while (eEnd < tokens.size() &&
               !iequals(tokens[eEnd].text, "architecture") &&
               !(iequals(tokens[eEnd].text, "end") && eEnd + 1 < tokens.size() &&
                 (iequals(tokens[eEnd + 1].text, "entity") ||
                  iequals(tokens[eEnd + 1].text, unitName) ||
                  tokens[eEnd + 1].text == ";"))) {
            ++eEnd;
        }
        // Pass 2a: entity `generic(...)`
        for (std::size_t t = e + 3; t + 1 < eEnd; ++t) {
            if (!iequals(tokens[t].text, "generic") || tokens[t + 1].text != "(") continue;
            int depth = 1;
            std::size_t close = t + 2;
            while (close < eEnd && depth > 0) {
                if (tokens[close].text == "(") ++depth;
                else if (tokens[close].text == ")") --depth;
                ++close;
            }
            if (depth != 0) break;
            const std::size_t listEnd = close - 1;
            std::size_t declStart = t + 2;
            int d = 0;
            for (std::size_t cur = declStart; cur <= listEnd; ++cur) {
                if (cur < listEnd) {
                    if (tokens[cur].text == "(") { ++d; continue; }
                    if (tokens[cur].text == ")") { if (d > 0) --d; continue; }
                    if (!(tokens[cur].text == ";" && d == 0)) continue;
                }
                const std::size_t declEnd = cur;
                std::optional<std::size_t> colonPos;
                std::size_t typeEnd = declEnd;
                int dd = 0;
                for (std::size_t k = declStart; k < declEnd; ++k) {
                    if (tokens[k].text == "(") ++dd;
                    else if (tokens[k].text == ")") { if (dd > 0) --dd; }
                    else if (dd == 0 && tokens[k].text == ":") {
                        if (k + 1 < declEnd && tokens[k + 1].text == "=") {
                            typeEnd = k;
                            break;
                        }
                        if (!colonPos) colonPos = k;
                    } else if (dd == 0 && tokens[k].text == ":=") {
                        typeEnd = k;
                        break;
                    }
                }
                if (colonPos && *colonPos + 1 < typeEnd) {
                    const auto typeInfo = parseVhdlTypeInfo(tokens, *colonPos + 1, typeEnd, env)
                                              .value_or(VarInfo{VarKind::Symbolic, std::nullopt, std::nullopt});
                    for (std::size_t n = declStart; n < *colonPos; ++n) {
                        if (tokens[n].kind != HdlTokenKind::Identifier) continue;
                        const auto name = toLower(tokens[n].text);
                        if (name == "constant") continue;
                        env.vars[name] = typeInfo;
                    }
                }
                declStart = cur + 1;
            }
            break;
        }
        // Pass 2b: entity `port(...)` dimension ranges
        for (std::size_t t = e + 3; t + 1 < eEnd; ++t) {
            if (!iequals(tokens[t].text, "port") || tokens[t + 1].text != "(") continue;
            int depth = 1;
            std::size_t close = t + 2;
            while (close < eEnd && depth > 0) {
                if (tokens[close].text == "(") ++depth;
                else if (tokens[close].text == ")") --depth;
                ++close;
            }
            if (depth != 0) break;
            const std::size_t listEnd = close - 1;
            std::size_t declStart = t + 2;
            int d = 0;
            for (std::size_t cur = declStart; cur <= listEnd; ++cur) {
                if (cur < listEnd) {
                    if (tokens[cur].text == "(") { ++d; continue; }
                    if (tokens[cur].text == ")") { if (d > 0) --d; continue; }
                    if (!(tokens[cur].text == ";" && d == 0)) continue;
                }
                const std::size_t declEnd = cur;
                std::optional<std::size_t> colonPos;
                std::size_t typeEnd = declEnd;
                int dd = 0;
                for (std::size_t k = declStart; k < declEnd; ++k) {
                    if (tokens[k].text == "(") ++dd;
                    else if (tokens[k].text == ")") { if (dd > 0) --dd; }
                    else if (dd == 0 && tokens[k].text == ":") {
                        if (k + 1 < declEnd && tokens[k + 1].text == "=") {
                            typeEnd = k;
                            break;
                        }
                        if (!colonPos) colonPos = k;
                    } else if (dd == 0 && tokens[k].text == ":=") {
                        typeEnd = k;
                        break;
                    }
                }
                if (colonPos && *colonPos + 1 < typeEnd) {
                    auto dims = parseTypeSpecDimsInScope(tokens, *colonPos + 1, typeEnd, env, {});
                    if (!dims.empty()) {
                        for (std::size_t n = declStart; n < *colonPos; ++n) {
                            if (tokens[n].kind != HdlTokenKind::Identifier) continue;
                            const auto name = toLower(tokens[n].text);
                            if (name == "signal") continue;
                            env.objectDims[name] = dims;
                        }
                    }
                }
                declStart = cur + 1;
            }
            break;
        }
        break;
    }

    // 3. Scan architecture declarative region (`architecture + 4 .. body`)
    scanDecls(architecture + 4, body);

    return env;
}

} // namespace fpga::parser::vhdl_gen
