#pragma once

#include "parser/design_parser.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fpga::analysis::detail {

// Normalized affine symbolic expression: `constant + sum(coeff * atom)`.
// Overridable module `parameter`s remain symbolic atoms so a hardcoded literal can
// NEVER falsely match an overridable parameter, while immutable `localparam`s expand
// symbolically in declaration order within their lexical scope.
struct ResetSymExpr {
    long long constant{0};
    std::map<std::string, long long> terms;

    [[nodiscard]] bool isConcrete() const noexcept { return terms.empty(); }

    void normalize() {
        for (auto it = terms.begin(); it != terms.end();) {
            if (it->second == 0) it = terms.erase(it);
            else ++it;
        }
    }

    [[nodiscard]] bool operator==(const ResetSymExpr& other) const = default;

    [[nodiscard]] std::string canonicalKey() const {
        std::string out;
        bool first = true;
        for (const auto& [k, c] : terms) {
            if (c == 0) continue;
            if (!first) out.push_back('+');
            first = false;
            out += std::to_string(c);
            out.push_back('*');
            out += k;
        }
        if (constant != 0 || first) {
            if (!first && constant > 0) out.push_back('+');
            out += std::to_string(constant);
        }
        return out;
    }

    static ResetSymExpr fromConst(long long v) {
        return ResetSymExpr{v, {}};
    }

    static ResetSymExpr fromAtom(std::string atom) {
        ResetSymExpr e;
        e.terms.emplace(std::move(atom), 1);
        return e;
    }

    static std::optional<ResetSymExpr> add(const ResetSymExpr& a, const ResetSymExpr& b) {
        constexpr long long kLim = 1'000'000'000'000LL;
        if (a.constant > kLim - std::abs(b.constant) || a.constant < -kLim + std::abs(b.constant)) {
            return std::nullopt;
        }
        ResetSymExpr out;
        out.constant = a.constant + b.constant;
        out.terms = a.terms;
        for (const auto& [k, c] : b.terms) {
            auto& dst = out.terms[k];
            if (dst > kLim - std::abs(c) || dst < -kLim + std::abs(c)) return std::nullopt;
            dst += c;
        }
        out.normalize();
        return out;
    }

    static std::optional<ResetSymExpr> neg(const ResetSymExpr& a) {
        ResetSymExpr out;
        out.constant = -a.constant;
        for (const auto& [k, c] : a.terms) out.terms[k] = -c;
        return out;
    }

    static std::optional<ResetSymExpr> sub(const ResetSymExpr& a, const ResetSymExpr& b) {
        const auto nb = neg(b);
        if (!nb) return std::nullopt;
        return add(a, *nb);
    }

    static std::optional<ResetSymExpr> mul(const ResetSymExpr& a, const ResetSymExpr& b) {
        constexpr long long kLim = 1'000'000'000'000LL;
        auto scale = [&](const ResetSymExpr& expr, long long k) -> std::optional<ResetSymExpr> {
            if (k == 0) return ResetSymExpr::fromConst(0);
            if (std::abs(expr.constant) > kLim / std::max(1LL, std::abs(k))) return std::nullopt;
            ResetSymExpr out;
            out.constant = expr.constant * k;
            for (const auto& [atom, c] : expr.terms) {
                if (std::abs(c) > kLim / std::max(1LL, std::abs(k))) return std::nullopt;
                out.terms[atom] = c * k;
            }
            out.normalize();
            return out;
        };
        if (a.isConcrete()) return scale(b, a.constant);
        if (b.isConcrete()) return scale(a, b.constant);
        return std::nullopt;
    }

    static std::optional<ResetSymExpr> div(const ResetSymExpr& a, const ResetSymExpr& b) {
        if (!b.isConcrete() || b.constant == 0) return std::nullopt;
        const long long d = b.constant;
        if (a.isConcrete()) return ResetSymExpr::fromConst(a.constant / d);
        if (a.constant % d != 0) return std::nullopt;
        ResetSymExpr out;
        out.constant = a.constant / d;
        for (const auto& [atom, c] : a.terms) {
            if (c % d != 0) return std::nullopt;
            out.terms[atom] = c / d;
        }
        out.normalize();
        return out;
    }
};

struct ResetSymRange {
    ResetSymExpr lo;
    ResetSymExpr hi;
    bool valid{false};
    bool hasDefaultBounds{false};
    long long defaultLo{0};
    long long defaultHi{0};

    [[nodiscard]] bool hasConcreteBounds() const noexcept {
        return valid && lo.isConcrete() && hi.isConcrete();
    }
};

struct ResetScopedParam {
    std::string name;
    std::size_t scopeBegin{0};
    std::size_t scopeEnd{0};
    std::size_t declPos{0};
    bool isOverridable{false};
    std::optional<ResetSymExpr> symExpr;
    std::optional<long long> defaultValue;
};

struct ResetRegDecl {
    std::string name;
    std::size_t scopeBegin{0};
    std::size_t scopeEnd{0};
    std::size_t declPos{0};
    std::vector<ResetSymRange> packedDims;
    std::vector<ResetSymRange> unpackedDims;
    bool hasUnknownPackedDim{false};
    bool hasUnknownUnpackedDim{false};
    bool isSigned{false};
    bool isIntegerType{false}; // integer / int / shortint / longint / byte
    bool ambiguous{false};
};

struct ResetModuleScopeInfo {
    std::size_t begin{0};
    std::size_t end{0};
    std::set<std::string> parameterNames;
    std::map<std::string, long long> defaultParamValues;
    std::vector<ResetScopedParam> scopedParams;
    std::map<std::string, std::vector<ResetRegDecl>> regDecls;
    std::map<std::string, std::pair<long long, long long>> packedConcreteRanges;
    std::map<std::string, long long> atomDefaultValues; // defaults for opaque atoms like pow2(...)

    [[nodiscard]] std::optional<long long> evalAtDefaults(const ResetSymExpr& expr) const {
        constexpr long long kLim = 1'000'000'000'000LL;
        long long total = expr.constant;
        for (const auto& [atom, coeff] : expr.terms) {
            if (coeff == 0) continue;
            std::optional<long long> atomVal;
            if (const auto it = defaultParamValues.find(atom); it != defaultParamValues.end()) {
                atomVal = it->second;
            } else if (const auto it2 = atomDefaultValues.find(atom); it2 != atomDefaultValues.end()) {
                atomVal = it2->second;
            }
            if (!atomVal) return std::nullopt;
            if (std::abs(*atomVal) > kLim / std::max(1LL, std::abs(coeff))) return std::nullopt;
            const long long term = (*atomVal) * coeff;
            if (total > kLim - std::abs(term) || total < -kLim + std::abs(term)) return std::nullopt;
            total += term;
        }
        return total;
    }

    [[nodiscard]] const ResetRegDecl* lookupRegDecl(const std::string& name, std::size_t pos) const {
        const auto it = regDecls.find(name);
        if (it == regDecls.end()) return nullptr;
        const ResetRegDecl* best = nullptr;
        std::size_t bestSpan = std::numeric_limits<std::size_t>::max();
        bool tieConflict = false;
        for (const auto& d : it->second) {
            if (pos < d.scopeBegin || pos > d.scopeEnd) continue;
            const std::size_t span = d.scopeEnd - d.scopeBegin;
            if (span < bestSpan) {
                best = &d;
                bestSpan = span;
                tieConflict = false;
            } else if (span == bestSpan) {
                tieConflict = true;
            }
        }
        if (!best || tieConflict || best->ambiguous) return nullptr;
        return best;
    }
};

inline std::optional<long long> parseResetVerilogLiteral(std::string_view raw) {
    if (raw.empty()) return std::nullopt;
    std::string clean;
    clean.reserve(raw.size());
    for (char c : raw) {
        if (c != '_') clean.push_back(c);
    }
    if (clean.empty()) return std::nullopt;
    const auto tick = clean.find('\'');
    if (tick == std::string::npos) {
        long long v = 0;
        const auto [p, ec] = std::from_chars(clean.data(), clean.data() + clean.size(), v);
        if (ec == std::errc{} && p == clean.data() + clean.size()) return v;
        return std::nullopt;
    }
    if (tick + 1 >= clean.size()) return std::nullopt;
    std::size_t pos = tick + 1;
    if (clean[pos] == 's' || clean[pos] == 'S') ++pos;
    if (pos >= clean.size()) return std::nullopt;
    const char baseCh = static_cast<char>(std::tolower(static_cast<unsigned char>(clean[pos])));
    if (baseCh == '0' && pos + 1 == clean.size()) return 0;
    int base = 0;
    if (baseCh == 'b') base = 2;
    else if (baseCh == 'o') base = 8;
    else if (baseCh == 'd') base = 10;
    else if (baseCh == 'h') base = 16;
    else return std::nullopt;
    const std::string digits = clean.substr(pos + 1);
    if (digits.empty()) return std::nullopt;
    for (char c : digits) {
        const char lc = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (lc == 'x' || lc == 'z' || lc == '?') return std::nullopt;
    }
    try {
        std::size_t idx = 0;
        const unsigned long long uv = std::stoull(digits, &idx, base);
        if (idx != digits.size() || uv > 1'000'000'000'000ULL) return std::nullopt;
        return static_cast<long long>(uv);
    } catch (...) {
        return std::nullopt;
    }
}

inline long long resetClog2(long long v) {
    if (v <= 1) return 0;
    unsigned long long u = static_cast<unsigned long long>(v - 1);
    long long bits = 0;
    while (u > 0) {
        u >>= 1U;
        ++bits;
    }
    return bits;
}

inline std::optional<ResetSymExpr> evalResetSymExpr(
    const std::vector<parser::HdlToken>& toks,
    std::size_t first,
    std::size_t last,
    const std::map<std::string, ResetSymExpr>& symEnv,
    const std::map<std::string, long long>& defaultEnv,
    std::map<std::string, long long>* atomDefaultsOut = nullptr) {

    auto evalDefaultOfSym = [&](const ResetSymExpr& e) -> std::optional<long long> {
        constexpr long long kLim = 1'000'000'000'000LL;
        long long total = e.constant;
        for (const auto& [atom, coeff] : e.terms) {
            if (coeff == 0) continue;
            std::optional<long long> av;
            if (const auto it = defaultEnv.find(atom); it != defaultEnv.end()) av = it->second;
            else if (atomDefaultsOut) {
                if (const auto it2 = atomDefaultsOut->find(atom); it2 != atomDefaultsOut->end()) av = it2->second;
            }
            if (!av) return std::nullopt;
            if (std::abs(*av) > kLim / std::max(1LL, std::abs(coeff))) return std::nullopt;
            total += (*av) * coeff;
        }
        return total;
    };

    std::function<std::optional<ResetSymExpr>(std::size_t, std::size_t, int)> eval =
        [&](std::size_t a, std::size_t b, int depth) -> std::optional<ResetSymExpr> {
        if (a >= b || depth > 48) return std::nullopt;
        while (a < b && toks[a].text == "(" && toks[b - 1].text == ")") {
            int d = 0;
            bool wraps = true;
            for (auto k = a; k < b; ++k) {
                if (toks[k].text == "(") ++d;
                else if (toks[k].text == ")") --d;
                if (d == 0 && k + 1 < b) { wraps = false; break; }
                if (d < 0) return std::nullopt;
            }
            if (!wraps || d != 0) break;
            ++a;
            --b;
        }
        if (a >= b) return std::nullopt;

        auto isUnaryAt = [&](std::size_t pos) {
            if (pos == a) return true;
            const auto& prev = toks[pos - 1].text;
            return prev == "+" || prev == "-" || prev == "*" || prev == "/" ||
                   prev == "<<" || prev == ">>" || prev == "**" || prev == "(";
        };

        // 1. Shifts: <<, >> (lowest precedence among supported constant ops)
        {
            int d = 0;
            for (auto k = b; k > a;) {
                --k;
                if (toks[k].text == ")" || toks[k].text == "]" || toks[k].text == "}") ++d;
                else if (toks[k].text == "(" || toks[k].text == "[" || toks[k].text == "{") --d;
                else if (d == 0 && (toks[k].text == "<<" || toks[k].text == ">>") && k > a) {
                    const auto l = eval(a, k, depth + 1);
                    const auto r = eval(k + 1, b, depth + 1);
                    if (!l || !r) return std::nullopt;
                    if (toks[k].text == "<<") {
                        if (l->isConcrete() && r->isConcrete()) {
                            if (l->constant < 0 || r->constant < 0 || r->constant > 30) return std::nullopt;
                            const long long shifted = l->constant << r->constant;
                            if (shifted > 1'000'000'000'000LL) return std::nullopt;
                            return ResetSymExpr::fromConst(shifted);
                        }
                        if (l->isConcrete() && l->constant == 1) {
                            const std::string atom = "pow2(" + r->canonicalKey() + ")";
                            if (atomDefaultsOut) {
                                if (const auto rv = evalDefaultOfSym(*r); rv && *rv >= 0 && *rv <= 30) {
                                    (*atomDefaultsOut)[atom] = (1LL << *rv);
                                }
                            }
                            return ResetSymExpr::fromAtom(atom);
                        }
                        return std::nullopt;
                    } else {
                        if (l->isConcrete() && r->isConcrete() && l->constant >= 0 && r->constant >= 0 && r->constant <= 30) {
                            return ResetSymExpr::fromConst(l->constant >> r->constant);
                        }
                        return std::nullopt;
                    }
                }
            }
        }

        // 2. Additive: +, -
        {
            int d = 0;
            for (auto k = b; k > a;) {
                --k;
                if (toks[k].text == ")" || toks[k].text == "]" || toks[k].text == "}") ++d;
                else if (toks[k].text == "(" || toks[k].text == "[" || toks[k].text == "{") --d;
                else if (d == 0 && (toks[k].text == "+" || toks[k].text == "-") && !isUnaryAt(k)) {
                    const auto l = eval(a, k, depth + 1);
                    const auto r = eval(k + 1, b, depth + 1);
                    if (!l || !r) return std::nullopt;
                    return toks[k].text == "+" ? ResetSymExpr::add(*l, *r) : ResetSymExpr::sub(*l, *r);
                }
            }
        }

        // 3. Multiplicative: *, /
        {
            int d = 0;
            for (auto k = b; k > a;) {
                --k;
                if (toks[k].text == ")" || toks[k].text == "]" || toks[k].text == "}") ++d;
                else if (toks[k].text == "(" || toks[k].text == "[" || toks[k].text == "{") --d;
                else if (d == 0 && (toks[k].text == "*" || toks[k].text == "/") && k > a) {
                    const auto l = eval(a, k, depth + 1);
                    const auto r = eval(k + 1, b, depth + 1);
                    if (!l || !r) return std::nullopt;
                    return toks[k].text == "*" ? ResetSymExpr::mul(*l, *r) : ResetSymExpr::div(*l, *r);
                }
            }
        }

        // 4. Power: **
        {
            int d = 0;
            for (auto k = a; k < b; ++k) {
                if (toks[k].text == "(" || toks[k].text == "[" || toks[k].text == "{") ++d;
                else if (toks[k].text == ")" || toks[k].text == "]" || toks[k].text == "}") --d;
                else if (d == 0 && toks[k].text == "**" && k > a) {
                    const auto l = eval(a, k, depth + 1);
                    const auto r = eval(k + 1, b, depth + 1);
                    if (!l || !r) return std::nullopt;
                    if (l->isConcrete() && r->isConcrete()) {
                        if (r->constant < 0 || r->constant > 30) return std::nullopt;
                        if (l->constant == 2) return ResetSymExpr::fromConst(1LL << r->constant);
                        long long acc = 1;
                        for (long long i = 0; i < r->constant; ++i) {
                            if (std::abs(acc) > 1'000'000'000'000LL / std::max(1LL, std::abs(l->constant))) {
                                return std::nullopt;
                            }
                            acc *= l->constant;
                        }
                        return ResetSymExpr::fromConst(acc);
                    }
                    if (l->isConcrete() && l->constant == 2) {
                        const std::string atom = "pow2(" + r->canonicalKey() + ")";
                        if (atomDefaultsOut) {
                            if (const auto rv = evalDefaultOfSym(*r); rv && *rv >= 0 && *rv <= 30) {
                                (*atomDefaultsOut)[atom] = (1LL << *rv);
                            }
                        }
                        return ResetSymExpr::fromAtom(atom);
                    }
                    return std::nullopt;
                }
            }
        }

        // 5. Unary +, -
        if (toks[a].text == "+") return eval(a + 1, b, depth + 1);
        if (toks[a].text == "-") {
            const auto r = eval(a + 1, b, depth + 1);
            if (!r) return std::nullopt;
            return ResetSymExpr::neg(*r);
        }

        // 6. $clog2(expr)
        if (toks[a].text == "$clog2" && a + 2 < b && toks[a + 1].text == "(" && toks[b - 1].text == ")") {
            const auto inner = eval(a + 2, b - 1, depth + 1);
            if (!inner) return std::nullopt;
            if (inner->isConcrete()) {
                if (inner->constant < 1) return std::nullopt;
                return ResetSymExpr::fromConst(resetClog2(inner->constant));
            }
            const std::string atom = "$clog2(" + inner->canonicalKey() + ")";
            if (atomDefaultsOut) {
                if (const auto iv = evalDefaultOfSym(*inner); iv && *iv >= 1) {
                    (*atomDefaultsOut)[atom] = resetClog2(*iv);
                }
            }
            return ResetSymExpr::fromAtom(atom);
        }

        // 7. Single token: literal or parameter/localparam identifier
        if (b == a + 1) {
            if (toks[a].kind == parser::HdlTokenKind::Number) {
                if (const auto lit = parseResetVerilogLiteral(toks[a].text)) {
                    return ResetSymExpr::fromConst(*lit);
                }
                return std::nullopt;
            }
            if (toks[a].kind == parser::HdlTokenKind::Identifier) {
                if (const auto it = symEnv.find(toks[a].text); it != symEnv.end()) {
                    return it->second;
                }
                return std::nullopt;
            }
        }
        return std::nullopt;
    };

    return eval(first, last, 0);
}

inline ResetSymRange makeResetSymRange(const ResetSymExpr& a,
                                       const ResetSymExpr& b,
                                       const ResetModuleScopeInfo& modInfo) {
    ResetSymRange out;
    const auto diff = ResetSymExpr::sub(a, b);
    if (diff && diff->isConcrete()) {
        if (diff->constant >= 0) {
            out.lo = b;
            out.hi = a;
        } else {
            out.lo = a;
            out.hi = b;
        }
        out.valid = true;
        const auto dLo = modInfo.evalAtDefaults(out.lo);
        const auto dHi = modInfo.evalAtDefaults(out.hi);
        if (dLo && dHi) {
            out.hasDefaultBounds = true;
            out.defaultLo = *dLo;
            out.defaultHi = *dHi;
        }
        return out;
    }
    // Symbolic difference (e.g. [DEPTH-1:0] or [0:DEPTH-1]):
    // Order endpoints strictly using evaluated default bounds and require non-empty default range.
    const auto da = modInfo.evalAtDefaults(a);
    const auto db = modInfo.evalAtDefaults(b);
    if (!da || !db) return out; // unresolvable default -> uncertain range
    if (*da >= *db) {
        out.lo = b;
        out.hi = a;
        out.defaultLo = *db;
        out.defaultHi = *da;
    } else {
        out.lo = a;
        out.hi = b;
        out.defaultLo = *da;
        out.defaultHi = *db;
    }
    out.hasDefaultBounds = true;
    out.valid = (out.defaultHi >= out.defaultLo);
    return out;
}

// Sound symbolic coverage predicate:
// Returns true iff for ALL parameter assignments, `[covLo, covHi]` provably covers `[declLo, declHi]`,
// i.e., `(declLo - covLo)` is concrete `>= 0` AND `(covHi - declHi)` is concrete `>= 0`.
inline bool resetSymIntervalCoversRange(const ResetSymExpr& covLo,
                                        const ResetSymExpr& covHi,
                                        const ResetSymRange& decl) {
    if (!decl.valid) return false;
    const auto dLo = ResetSymExpr::sub(decl.lo, covLo);
    const auto dHi = ResetSymExpr::sub(covHi, decl.hi);
    return dLo.has_value() && dLo->isConcrete() && dLo->constant >= 0 &&
           dHi.has_value() && dHi->isConcrete() && dHi->constant >= 0;
}

struct ResetSymInterval {
    ResetSymExpr lo;
    ResetSymExpr hi;
};

// Sound symbolic interval union check:
// Merges adjacent/overlapping intervals only when the boundary relationship is proven
// by concrete integer differences (never relies on overridable parameter defaults!).
inline bool resetSymIntervalSetCoversRange(std::vector<ResetSymInterval> intervals,
                                           const ResetSymRange& decl,
                                           const ResetModuleScopeInfo& modInfo) {
    if (!decl.valid || intervals.empty()) return false;
    // Fast single-interval check
    for (const auto& iv : intervals) {
        if (resetSymIntervalCoversRange(iv.lo, iv.hi, decl)) return true;
    }
    // Discard intervals that are provably empty at defaults
    std::vector<ResetSymInterval> active;
    active.reserve(intervals.size());
    for (auto& iv : intervals) {
        const auto dLo = modInfo.evalAtDefaults(iv.lo);
        const auto dHi = modInfo.evalAtDefaults(iv.hi);
        if (dLo && dHi && *dHi < *dLo) continue;
        active.push_back(std::move(iv));
    }
    if (active.empty()) return false;

    // Fixed-point merge (bounded by O(N^2), tiny N in practice; cap at 64 intervals)
    if (active.size() > 64) active.resize(64);
    bool changed = true;
    for (int iter = 0; iter < 64 && changed; ++iter) {
        changed = false;
        for (std::size_t i = 0; i < active.size(); ++i) {
            for (std::size_t j = 0; j < active.size(); ++j) {
                if (i == j) continue;
                const auto& A = active[i];
                const auto& B = active[j];
                // Case 1: B extends A on the right: `A.lo <= B.lo <= A.hi + 1` (both concrete diffs!)
                const auto bLoMinusALo = ResetSymExpr::sub(B.lo, A.lo);
                const auto bLoMinusAHi = ResetSymExpr::sub(B.lo, A.hi);
                if (bLoMinusALo && bLoMinusALo->isConcrete() && bLoMinusALo->constant >= 0 &&
                    bLoMinusAHi && bLoMinusAHi->isConcrete() && bLoMinusAHi->constant <= 1) {
                    const auto bHiMinusAHi = ResetSymExpr::sub(B.hi, A.hi);
                    ResetSymExpr mergedHi = A.hi;
                    bool canMerge = false;
                    if (bHiMinusAHi && bHiMinusAHi->isConcrete()) {
                        mergedHi = (bHiMinusAHi->constant >= 0) ? B.hi : A.hi;
                        canMerge = true;
                    } else {
                        // Even when B.hi is symbolic (e.g. A=[0,0], B=[1,DEPTH-1]),
                        // `A.lo <= B.lo <= A.hi + 1` guarantees `A U B >= [A.lo, B.hi]` for ALL integer values!
                        mergedHi = B.hi;
                        canMerge = true;
                    }
                    if (canMerge) {
                        ResetSymInterval merged{A.lo, mergedHi};
                        if (resetSymIntervalCoversRange(merged.lo, merged.hi, decl)) return true;
                        active[i] = std::move(merged);
                        active.erase(active.begin() + static_cast<std::ptrdiff_t>(j));
                        changed = true;
                        break;
                    }
                }
            }
            if (changed) break;
        }
    }
    for (const auto& iv : active) {
        if (resetSymIntervalCoversRange(iv.lo, iv.hi, decl)) return true;
    }
    return false;
}

// Build scoped parameter and packed/unpacked register declaration map for a module `[m, mEnd]`.
inline ResetModuleScopeInfo buildResetModuleScopeInfo(const std::vector<parser::HdlToken>& tokens,
                                                      std::size_t m,
                                                      std::size_t mEnd) {
    ResetModuleScopeInfo info;
    info.begin = m;
    info.end = mEnd;

    auto findMatchingBracket = [&](std::size_t openPos, std::size_t limit,
                                   std::string_view openTok, std::string_view closeTok) -> std::size_t {
        if (openPos >= limit || tokens[openPos].text != openTok) return limit;
        int d = 0;
        for (std::size_t k = openPos; k < limit; ++k) {
            if (tokens[k].text == openTok) ++d;
            else if (tokens[k].text == closeTok) {
                if (--d == 0) return k;
            }
        }
        return limit;
    };

    auto skipPair = [&](std::size_t pos, std::size_t limit,
                        std::string_view openKw, std::string_view closeKw) -> std::size_t {
        int d = 0;
        for (std::size_t k = pos; k < limit; ++k) {
            if (tokens[k].text == openKw) ++d;
            else if (tokens[k].text == closeKw) {
                if (--d == 0) return k + 1;
            }
        }
        return limit;
    };

    // Detect whether module has an ANSI `#(...)` parameter header (Verilog-2001 rule:
    // if `#(...)` is present, body `parameter` declarations behave as `localparam`).
    bool hasAnsiParamHeader = false;
    std::size_t ansiHeaderEnd = m;
    {
        std::size_t c = m + 1;
        if (c < mEnd && tokens[c].kind == parser::HdlTokenKind::Identifier) ++c;
        while (c < mEnd && tokens[c].text == "import") {
            while (c < mEnd && tokens[c].text != ";") ++c;
            if (c < mEnd) ++c;
        }
        if (c + 1 < mEnd && tokens[c].text == "#" && tokens[c + 1].text == "(") {
            const auto closeP = findMatchingBracket(c + 1, mEnd, "(", ")");
            if (closeP < mEnd) {
                hasAnsiParamHeader = true;
                ansiHeaderEnd = closeP;
            }
        }
    }

    // Also collect SystemVerilog `enum ... { EnumA [= val], EnumB, ... }` enumerator constants
    // within this module so `q <= CmIdle;` is recognized as a constant reset value for R-6-2.
    for (std::size_t k = m; k + 3 < mEnd; ++k) {
        if (tokens[k].text != "enum") continue;
        std::size_t cur = k + 1;
        while (cur < mEnd && tokens[cur].text != "{" && tokens[cur].text != ";") ++cur;
        if (cur >= mEnd || tokens[cur].text != "{") continue;
        const std::size_t closeBrace = findMatchingBracket(cur, mEnd, "{", "}");
        if (closeBrace >= mEnd) continue;
        int paren = 0, brack = 0;
        bool expectName = true;
        for (std::size_t e = cur + 1; e < closeBrace; ++e) {
            const auto& et = tokens[e].text;
            if (et == "(") { ++paren; continue; }
            if (et == ")" && paren > 0) { --paren; continue; }
            if (et == "[") { ++brack; continue; }
            if (et == "]" && brack > 0) { --brack; continue; }
            if (paren == 0 && brack == 0 && et == ",") { expectName = true; continue; }
            if (paren == 0 && brack == 0 && et == "=") { expectName = false; continue; }
            if (expectName && paren == 0 && brack == 0 &&
                tokens[e].kind == parser::HdlTokenKind::Identifier) {
                info.parameterNames.insert(et);
                expectName = false;
            }
        }
        k = closeBrace;
    }

    // Build lexical scope spans for `begin ... end` inside `generate` (and skip function/task/class/always bodies).
    struct ScopeSpan { std::size_t begin; std::size_t end; };
    std::vector<ScopeSpan> genBeginSpans;
    {
        std::vector<std::size_t> beginStack;
        int genDepth = 0;
        for (std::size_t k = m; k < mEnd; ++k) {
            const auto& t = tokens[k].text;
            if (t == "function") { k = skipPair(k, mEnd, "function", "endfunction") - 1; continue; }
            if (t == "task") { k = skipPair(k, mEnd, "task", "endtask") - 1; continue; }
            if (t == "class") { k = skipPair(k, mEnd, "class", "endclass") - 1; continue; }
            if (t == "specify") { k = skipPair(k, mEnd, "specify", "endspecify") - 1; continue; }
            if (t == "always" || t == "always_ff" || t == "always_comb" || t == "always_latch" ||
                t == "initial" || t == "final") {
                // Skip procedural body cleanly so procedural begin/end don't masquerade as generate scopes
                std::size_t b = k + 1;
                if ((t == "always" || t == "always_ff") && b < mEnd && tokens[b].text == "@") {
                    ++b;
                    if (b < mEnd && tokens[b].text == "(") b = findMatchingBracket(b, mEnd, "(", ")") + 1;
                    else if (b < mEnd) ++b;
                }
                int bd = 0, pd = 0;
                bool sawBlock = false;
                for (; b < mEnd; ++b) {
                    const auto& bt = tokens[b].text;
                    if (bt == "(") { ++pd; continue; }
                    if (bt == ")") { if (pd > 0) --pd; continue; }
                    if (pd > 0) continue;
                    if (bt == "begin" || bt == "case" || bt == "casex" || bt == "casez") { ++bd; sawBlock = true; }
                    else if (bt == "end" || bt == "endcase") { if (bd > 0) --bd; if (bd == 0 && sawBlock) break; }
                    else if (bt == ";" && bd == 0) break;
                }
                k = b;
                continue;
            }
            if (t == "generate") { ++genDepth; continue; }
            if (t == "endgenerate") { if (genDepth > 0) --genDepth; continue; }
            if (genDepth > 0 && t == "begin") {
                beginStack.push_back(k);
            } else if (genDepth > 0 && t == "end" && !beginStack.empty()) {
                genBeginSpans.push_back({beginStack.back(), k});
                beginStack.pop_back();
            }
        }
    }

    auto enclosingScopeFor = [&](std::size_t pos) -> ScopeSpan {
        ScopeSpan best{m, mEnd};
        for (const auto& sp : genBeginSpans) {
            if (pos >= sp.begin && pos <= sp.end && (sp.end - sp.begin) < (best.end - best.begin)) {
                best = sp;
            }
        }
        return best;
    };

    auto buildSymEnvAt = [&](std::size_t pos) -> std::pair<std::map<std::string, ResetSymExpr>,
                                                           std::map<std::string, long long>> {
        std::map<std::string, ResetSymExpr> symEnv;
        std::map<std::string, long long> defEnv;
        // Apply parameters in scope order (outermost first, declaration order within scope)
        std::vector<const ResetScopedParam*> visible;
        for (const auto& sp : info.scopedParams) {
            if (sp.declPos <= pos && pos >= sp.scopeBegin && pos <= sp.scopeEnd) {
                visible.push_back(&sp);
            }
        }
        std::stable_sort(visible.begin(), visible.end(), [](const ResetScopedParam* a, const ResetScopedParam* b) {
            const auto spanA = a->scopeEnd - a->scopeBegin;
            const auto spanB = b->scopeEnd - b->scopeBegin;
            if (spanA != spanB) return spanA > spanB; // outer first so inner shadows outer
            return a->declPos < b->declPos;
        });
        for (const auto* sp : visible) {
            if (sp->symExpr) symEnv[sp->name] = *sp->symExpr;
            if (sp->defaultValue) defEnv[sp->name] = *sp->defaultValue;
        }
        return {std::move(symEnv), std::move(defEnv)};
    };

    // Pass 1: Collect parameters and localparams (skipping function/task/class/specify bodies)
    for (std::size_t k = m; k < mEnd; ++k) {
        const auto& tk = tokens[k].text;
        if (tk == "function") { k = skipPair(k, mEnd, "function", "endfunction") - 1; continue; }
        if (tk == "task") { k = skipPair(k, mEnd, "task", "endtask") - 1; continue; }
        if (tk == "class") { k = skipPair(k, mEnd, "class", "endclass") - 1; continue; }
        if (tk == "specify") { k = skipPair(k, mEnd, "specify", "endspecify") - 1; continue; }
        if (tk != "parameter" && tk != "localparam") continue;

        const bool inAnsiHeader = hasAnsiParamHeader && (k < ansiHeaderEnd);
        const bool isOverridable = (tk == "parameter");
        const ScopeSpan scope = inAnsiHeader ? ScopeSpan{m, mEnd} : enclosingScopeFor(k);

        std::size_t segment = k + 1;
        int depth = 0;
        for (std::size_t cursor = segment; cursor < mEnd; ++cursor) {
            const auto& text = tokens[cursor].text;
            if (depth == 0 && (text == ";" || text == ")" || text == ",")) {
                for (std::size_t eq = segment; eq < cursor; ++eq) {
                    if (tokens[eq].text == "=" && eq > segment &&
                        tokens[eq - 1].kind == parser::HdlTokenKind::Identifier) {
                        const std::string& pname = tokens[eq - 1].text;
                        info.parameterNames.insert(pname);
                        auto [symEnv, defEnv] = buildSymEnvAt(k);
                        const auto rhsSym = evalResetSymExpr(tokens, eq + 1, cursor, symEnv, defEnv, &info.atomDefaultValues);
                        // Also evaluate pure concrete default value by substituting parameter defaults
                        std::map<std::string, ResetSymExpr> defAsSym;
                        for (const auto& [dn, dv] : defEnv) defAsSym[dn] = ResetSymExpr::fromConst(dv);
                        const auto rhsDef = evalResetSymExpr(tokens, eq + 1, cursor, defAsSym, defEnv, &info.atomDefaultValues);
                        std::optional<long long> defVal = (rhsDef && rhsDef->isConcrete()) ? std::optional<long long>(rhsDef->constant) : std::nullopt;

                        ResetScopedParam sp;
                        sp.name = pname;
                        sp.scopeBegin = scope.begin;
                        sp.scopeEnd = scope.end;
                        sp.declPos = k;
                        sp.isOverridable = isOverridable;
                        sp.defaultValue = defVal;
                        if (isOverridable) {
                            sp.symExpr = ResetSymExpr::fromAtom(pname);
                        } else if (rhsSym) {
                            sp.symExpr = *rhsSym;
                        }
                        if (defVal && scope.begin == m && scope.end == mEnd) {
                            info.defaultParamValues[pname] = *defVal;
                        }
                        info.scopedParams.push_back(std::move(sp));
                        break;
                    }
                }
                if (text == ";" || text == ")") break;
                segment = cursor + 1;
                continue;
            }
            if (text == "(" || text == "[" || text == "{") ++depth;
            else if (text == ")" || text == "]" || text == "}") --depth;
        }
    }

    auto parseBracketRange = [&](std::size_t openPos, std::size_t limit,
                                 std::size_t evalPos, bool allowSvSizeOnly,
                                 std::size_t& closePosOut, ResetSymRange& rangeOut) -> bool {
        rangeOut = {};
        closePosOut = limit;
        if (openPos >= limit || tokens[openPos].text != "[") return false;
        int bDepth = 0;
        std::size_t colonPos = limit;
        for (std::size_t k = openPos; k < limit; ++k) {
            if (tokens[k].text == "[") ++bDepth;
            else if (tokens[k].text == "]") {
                if (--bDepth == 0) { closePosOut = k; break; }
            } else if (bDepth == 1 && tokens[k].text == ":" && colonPos == limit) {
                colonPos = k;
            }
        }
        if (closePosOut == limit) return false;
        auto [symEnv, defEnv] = buildSymEnvAt(evalPos);
        // Temporarily expose scoped defaults in a local copy for makeResetSymRange
        ResetModuleScopeInfo evalCtx = info;
        for (const auto& [dn, dv] : defEnv) evalCtx.defaultParamValues[dn] = dv;
        if (colonPos < closePosOut) {
            const auto lhs = evalResetSymExpr(tokens, openPos + 1, colonPos, symEnv, defEnv, &evalCtx.atomDefaultValues);
            const auto rhs = evalResetSymExpr(tokens, colonPos + 1, closePosOut, symEnv, defEnv, &evalCtx.atomDefaultValues);
            info.atomDefaultValues.insert(evalCtx.atomDefaultValues.begin(), evalCtx.atomDefaultValues.end());
            if (!lhs || !rhs) return false;
            rangeOut = makeResetSymRange(*lhs, *rhs, evalCtx);
            return rangeOut.valid;
        }
        if (allowSvSizeOnly) {
            const auto sz = evalResetSymExpr(tokens, openPos + 1, closePosOut, symEnv, defEnv, &evalCtx.atomDefaultValues);
            info.atomDefaultValues.insert(evalCtx.atomDefaultValues.begin(), evalCtx.atomDefaultValues.end());
            if (!sz) return false;
            const auto hi = ResetSymExpr::sub(*sz, ResetSymExpr::fromConst(1));
            if (!hi) return false;
            rangeOut = makeResetSymRange(ResetSymExpr::fromConst(0), *hi, evalCtx);
            return rangeOut.valid;
        }
        return false;
    };

    // Pass 2: Collect register/variable declarations with BOTH packed & unpacked dimensions and scope
    static const std::set<std::string_view> kRegTypeKeywords{
        "reg", "logic", "bit", "integer", "int", "shortint", "longint", "byte"
    };
    static const std::set<std::string_view> kStopDeclKeywords{
        "input", "output", "inout", "reg", "wire", "logic", "bit",
        "integer", "int", "shortint", "longint", "byte",
        "parameter", "localparam", "assign", "always", "always_ff",
        "always_comb", "always_latch", "initial", "generate", "endgenerate",
        "module", "endmodule"
    };
    for (std::size_t k = m; k < mEnd; ++k) {
        const auto& tk = tokens[k].text;
        if (tk == "function") { k = skipPair(k, mEnd, "function", "endfunction") - 1; continue; }
        if (tk == "task") { k = skipPair(k, mEnd, "task", "endtask") - 1; continue; }
        if (tk == "class") { k = skipPair(k, mEnd, "class", "endclass") - 1; continue; }
        if (tk == "specify") { k = skipPair(k, mEnd, "specify", "endspecify") - 1; continue; }
        if (tk == "for" && k + 1 < mEnd && tokens[k + 1].text == "(") {
            // Skip `for (int i = 0; ...)` header declarations
            k = findMatchingBracket(k + 1, mEnd, "(", ")");
            continue;
        }
        if (tokens[k].kind != parser::HdlTokenKind::Identifier || !kRegTypeKeywords.contains(tk)) {
            continue;
        }
        const bool isIntType = (tk == "integer" || tk == "int" || tk == "shortint" || tk == "longint" || tk == "byte");
        bool isSigned = isIntType;
        std::size_t cur = k + 1;
        while (cur < mEnd && (tokens[cur].text == "signed" || tokens[cur].text == "unsigned" || tokens[cur].text == "var")) {
            if (tokens[cur].text == "signed") isSigned = true;
            else if (tokens[cur].text == "unsigned") isSigned = false;
            ++cur;
        }

        // Parse 0+ packed dimensions before declarator identifier(s)
        std::vector<ResetSymRange> packedDims;
        bool hasUnknownPacked = false;
        while (cur < mEnd && tokens[cur].text == "[") {
            std::size_t bClose = mEnd;
            ResetSymRange r;
            if (parseBracketRange(cur, mEnd, k, false, bClose, r)) {
                packedDims.push_back(std::move(r));
            } else {
                hasUnknownPacked = true;
            }
            if (bClose == mEnd) break;
            cur = bClose + 1;
        }

        const ScopeSpan scope = enclosingScopeFor(k);
        // Parse comma-separated declarator list: `name [unpacked]... [= init], ... ;` (or `)` in ANSI port list)
        while (cur < mEnd && tokens[cur].text != ";" && tokens[cur].text != ")") {
            if (tokens[cur].kind == parser::HdlTokenKind::Identifier && kStopDeclKeywords.contains(tokens[cur].text)) {
                break;
            }
            if (tokens[cur].kind != parser::HdlTokenKind::Identifier) {
                ++cur;
                continue;
            }
            const std::string declName = tokens[cur].text;
            std::size_t next = cur + 1;
            std::vector<ResetSymRange> unpackedDims;
            bool hasUnknownUnpacked = false;
            while (next < mEnd && tokens[next].text == "[") {
                std::size_t bClose = mEnd;
                ResetSymRange r;
                if (parseBracketRange(next, mEnd, k, true, bClose, r)) {
                    unpackedDims.push_back(std::move(r));
                } else {
                    hasUnknownUnpacked = true;
                }
                if (bClose == mEnd) { next = mEnd; break; }
                next = bClose + 1;
            }
            // Check valid declarator terminator (`,`, `;`, `)`, `=`)
            const bool validTerm = (next >= mEnd || tokens[next].text == "," ||
                                    tokens[next].text == ";" || tokens[next].text == ")" ||
                                    tokens[next].text == "=");
            if (validTerm) {
                ResetRegDecl rd;
                rd.name = declName;
                rd.scopeBegin = scope.begin;
                rd.scopeEnd = scope.end;
                rd.declPos = cur;
                rd.packedDims = packedDims;
                rd.unpackedDims = std::move(unpackedDims);
                rd.hasUnknownPackedDim = hasUnknownPacked;
                rd.hasUnknownUnpackedDim = hasUnknownUnpacked;
                rd.isSigned = isSigned;
                rd.isIntegerType = isIntType;
                info.regDecls[declName].push_back(rd);

                // Populate legacy concrete packed bit range for 1D packed vectors (no unpacked dims)
                if (rd.unpackedDims.empty() && !rd.hasUnknownUnpackedDim &&
                    rd.packedDims.size() == 1 && !rd.hasUnknownPackedDim &&
                    rd.packedDims[0].hasDefaultBounds &&
                    rd.packedDims[0].defaultHi - rd.packedDims[0].defaultLo <= 4096) {
                    info.packedConcreteRanges[declName] = {rd.packedDims[0].defaultLo, rd.packedDims[0].defaultHi};
                }
            }
            // Skip optional `= initializer` up to next top-level `,` / `;` / `)`
            if (next < mEnd && tokens[next].text == "=") {
                int d = 0;
                ++next;
                while (next < mEnd) {
                    const auto& nt = tokens[next].text;
                    if (d == 0 && (nt == "," || nt == ";" || nt == ")")) break;
                    if (nt == "(" || nt == "[" || nt == "{") ++d;
                    else if (nt == ")" || nt == "]" || nt == "}") --d;
                    ++next;
                }
            }
            if (next < mEnd && tokens[next].text == ",") {
                cur = next + 1;
                continue;
            }
            cur = next;
            break;
        }
    }

    return info;
}

struct ActiveResetLoop {
    std::string varName;
    ResetSymExpr lo;
    ResetSymExpr hi;
    long long defaultLo{0};
    long long defaultHi{0};
    int step{1}; // +1 or -1
};

// Parse a static bounded unit-step `for (init; cond; step)` header in `tokens[forTok..headerClose]`.
inline std::optional<ActiveResetLoop> parseStaticBoundedResetForHeader(
    const std::vector<parser::HdlToken>& tokens,
    std::size_t forTok,
    std::size_t headerClose,
    const ResetModuleScopeInfo& modInfo,
    std::size_t evalPos,
    const std::vector<ActiveResetLoop>& enclosingLoops) {
    if (forTok + 2 >= headerClose || tokens[forTok].text != "for" || tokens[forTok + 1].text != "(") {
        return std::nullopt;
    }
    // Split into exact 3 clauses by top-level `;`
    std::vector<std::size_t> semis;
    int d = 0;
    for (std::size_t k = forTok + 2; k < headerClose; ++k) {
        const auto& t = tokens[k].text;
        if (t == "(" || t == "[" || t == "{") ++d;
        else if (t == ")" || t == "]" || t == "}") --d;
        else if (d == 0 && t == ";") semis.push_back(k);
        else if (d == 0 && t == ",") return std::nullopt; // reject comma multi-init/step
    }
    if (semis.size() != 2) return std::nullopt;

    const std::size_t initBegin = forTok + 2, initEnd = semis[0];
    const std::size_t condBegin = semis[0] + 1, condEnd = semis[1];
    const std::size_t stepBegin = semis[1] + 1, stepEnd = headerClose;
    if (initBegin >= initEnd || condBegin >= condEnd || stepBegin >= stepEnd) return std::nullopt;

    // Build visible symbolic + default parameter environment at `evalPos`
    std::map<std::string, ResetSymExpr> symEnv;
    std::map<std::string, long long> defEnv;
    {
        std::vector<const ResetScopedParam*> visible;
        for (const auto& sp : modInfo.scopedParams) {
            if (sp.declPos <= evalPos && evalPos >= sp.scopeBegin && evalPos <= sp.scopeEnd) {
                visible.push_back(&sp);
            }
        }
        std::stable_sort(visible.begin(), visible.end(), [](const ResetScopedParam* a, const ResetScopedParam* b) {
            const auto sA = a->scopeEnd - a->scopeBegin;
            const auto sB = b->scopeEnd - b->scopeBegin;
            if (sA != sB) return sA > sB;
            return a->declPos < b->declPos;
        });
        for (const auto* sp : visible) {
            if (sp->symExpr) symEnv[sp->name] = *sp->symExpr;
            if (sp->defaultValue) defEnv[sp->name] = *sp->defaultValue;
        }
    }
    std::map<std::string, long long> localAtomDefs = modInfo.atomDefaultValues;

    // 1. Parse init: `[int|integer] <iv> = <initExpr>`
    std::size_t iCur = initBegin;
    bool declaredSignedIntInline = false;
    if (iCur < initEnd && (tokens[iCur].text == "int" || tokens[iCur].text == "integer")) {
        declaredSignedIntInline = true;
        ++iCur;
    }
    if (iCur + 2 >= initEnd || tokens[iCur].kind != parser::HdlTokenKind::Identifier ||
        tokens[iCur + 1].text != "=") {
        return std::nullopt;
    }
    const std::string iv = tokens[iCur].text;
    if (modInfo.parameterNames.contains(iv)) return std::nullopt;
    for (const auto& enc : enclosingLoops) {
        if (enc.varName == iv) return std::nullopt; // shadowed enclosing induction var
    }
    const auto initVal = evalResetSymExpr(tokens, iCur + 2, initEnd, symEnv, defEnv, &localAtomDefs);
    if (!initVal) return std::nullopt;

    // 2. Parse step: must be exact unit step (+1 or -1) on `iv`
    // Note: `standardTokensView` leaves `++`, `--`, `+=`, `-=` as two adjacent single-char symbol tokens;
    // handle both merged and split forms cleanly.
    int stepDir = 0;
    const std::size_t sLen = stepEnd - stepBegin;
    auto isAdjacent = [&](std::size_t a, std::size_t b) {
        return tokens[b].offset == tokens[a].offset + tokens[a].text.size();
    };
    if (sLen == 2) {
        if ((tokens[stepBegin].text == iv && tokens[stepBegin + 1].text == "++") ||
            (tokens[stepBegin].text == "++" && tokens[stepBegin + 1].text == iv)) {
            stepDir = +1;
        } else if ((tokens[stepBegin].text == iv && tokens[stepBegin + 1].text == "--") ||
                   (tokens[stepBegin].text == "--" && tokens[stepBegin + 1].text == iv)) {
            stepDir = -1;
        }
    } else if (sLen == 3) {
        if (tokens[stepBegin].text == iv &&
            (tokens[stepBegin + 1].text == "+=" || tokens[stepBegin + 1].text == "-=")) {
            const auto sv = parseResetVerilogLiteral(tokens[stepBegin + 2].text);
            if (sv && *sv == 1) stepDir = (tokens[stepBegin + 1].text == "+=") ? +1 : -1;
        } else if (tokens[stepBegin].text == iv && tokens[stepBegin + 1].text == "+" &&
                   tokens[stepBegin + 2].text == "+" && isAdjacent(stepBegin + 1, stepBegin + 2)) {
            stepDir = +1;
        } else if (tokens[stepBegin].text == "+" && tokens[stepBegin + 1].text == "+" &&
                   tokens[stepBegin + 2].text == iv && isAdjacent(stepBegin, stepBegin + 1)) {
            stepDir = +1;
        } else if (tokens[stepBegin].text == iv && tokens[stepBegin + 1].text == "-" &&
                   tokens[stepBegin + 2].text == "-" && isAdjacent(stepBegin + 1, stepBegin + 2)) {
            stepDir = -1;
        } else if (tokens[stepBegin].text == "-" && tokens[stepBegin + 1].text == "-" &&
                   tokens[stepBegin + 2].text == iv && isAdjacent(stepBegin, stepBegin + 1)) {
            stepDir = -1;
        }
    } else if (sLen == 4 && tokens[stepBegin].text == iv &&
               (tokens[stepBegin + 1].text == "+" || tokens[stepBegin + 1].text == "-") &&
               tokens[stepBegin + 2].text == "=" && isAdjacent(stepBegin + 1, stepBegin + 2)) {
        const auto sv = parseResetVerilogLiteral(tokens[stepBegin + 3].text);
        if (sv && *sv == 1) stepDir = (tokens[stepBegin + 1].text == "+") ? +1 : -1;
    } else if (sLen == 5 && tokens[stepBegin].text == iv && tokens[stepBegin + 1].text == "=") {
        // `iv = iv + 1` | `iv = 1 + iv` | `iv = iv - 1`
        const auto& a = tokens[stepBegin + 2].text;
        const auto& op = tokens[stepBegin + 3].text;
        const auto& b = tokens[stepBegin + 4].text;
        if (op == "+") {
            if (a == iv && parseResetVerilogLiteral(b) == std::optional<long long>(1)) stepDir = +1;
            else if (b == iv && parseResetVerilogLiteral(a) == std::optional<long long>(1)) stepDir = +1;
        } else if (op == "-") {
            if (a == iv && parseResetVerilogLiteral(b) == std::optional<long long>(1)) stepDir = -1;
        }
    }
    if (stepDir == 0) return std::nullopt;

    // 3. Parse cond: single comparison between `iv` and constant/symbolic `boundExpr`
    // Strip outer parens around entire cond
    std::size_t cA = condBegin, cB = condEnd;
    while (cA < cB && tokens[cA].text == "(" && tokens[cB - 1].text == ")") {
        int pd = 0; bool wraps = true;
        for (std::size_t k = cA; k < cB; ++k) {
            if (tokens[k].text == "(") ++pd;
            else if (tokens[k].text == ")") --pd;
            if (pd == 0 && k + 1 < cB) { wraps = false; break; }
        }
        if (!wraps || pd != 0) break;
        ++cA; --cB;
    }
    std::size_t cmpPos = cB;
    int cd = 0;
    for (std::size_t k = cA; k < cB; ++k) {
        const auto& t = tokens[k].text;
        if (t == "(" || t == "[" || t == "{") ++cd;
        else if (t == ")" || t == "]" || t == "}") --cd;
        else if (cd == 0) {
            if (t == "&&" || t == "||" || t == "&" || t == "|") return std::nullopt; // compound cond rejected
            if (t == "<" || t == "<=" || t == ">" || t == ">=" || t == "!=") {
                if (cmpPos != cB) return std::nullopt; // multiple comparisons
                cmpPos = k;
            }
        }
    }
    if (cmpPos == cB || cmpPos == cA || cmpPos + 1 >= cB) return std::nullopt;

    std::string normOp;
    std::size_t boundA = 0, boundB = 0;
    if (cmpPos == cA + 1 && tokens[cA].text == iv) {
        normOp = tokens[cmpPos].text;
        boundA = cmpPos + 1;
        boundB = cB;
    } else if (cmpPos + 2 == cB && tokens[cmpPos + 1].text == iv) {
        const auto& rawOp = tokens[cmpPos].text;
        if (rawOp == "<") normOp = ">";
        else if (rawOp == "<=") normOp = ">=";
        else if (rawOp == ">") normOp = "<";
        else if (rawOp == ">=") normOp = "<=";
        else if (rawOp == "!=") normOp = "!=";
        boundA = cA;
        boundB = cmpPos;
    } else {
        return std::nullopt;
    }

    const auto boundVal = evalResetSymExpr(tokens, boundA, boundB, symEnv, defEnv, &localAtomDefs);
    if (!boundVal) return std::nullopt;

    // Derive inclusive [lo, hi] from (stepDir, normOp, initVal, boundVal)
    ResetSymExpr lo, hi;
    if (stepDir == +1) {
        lo = *initVal;
        if (normOp == "<" || normOp == "!=") {
            const auto h = ResetSymExpr::sub(*boundVal, ResetSymExpr::fromConst(1));
            if (!h) return std::nullopt;
            hi = *h;
        } else if (normOp == "<=") {
            hi = *boundVal;
        } else {
            return std::nullopt;
        }
    } else { // stepDir == -1
        hi = *initVal;
        if (normOp == ">" || normOp == "!=") {
            const auto l = ResetSymExpr::add(*boundVal, ResetSymExpr::fromConst(1));
            if (!l) return std::nullopt;
            lo = *l;
        } else if (normOp == ">=") {
            lo = *boundVal;
        } else {
            return std::nullopt;
        }
    }

    // Evaluate defaults to verify non-empty and reasonably bounded loop
    ResetModuleScopeInfo evalCtx = modInfo;
    for (const auto& [dn, dv] : defEnv) evalCtx.defaultParamValues[dn] = dv;
    evalCtx.atomDefaultValues = localAtomDefs;
    const auto dLo = evalCtx.evalAtDefaults(lo);
    const auto dHi = evalCtx.evalAtDefaults(hi);
    if (!dLo || !dHi) return std::nullopt;
    if (*dHi < *dLo || (*dHi - *dLo) > 65536) return std::nullopt;

    // Soundness check for narrow unsigned loop variable wrap-around / infinite loop
    if (!declaredSignedIntInline) {
        if (const auto* ivDecl = modInfo.lookupRegDecl(iv, evalPos)) {
            if (!ivDecl->isIntegerType && !ivDecl->isSigned) {
                // Unsigned reg/logic loop variable
                if (stepDir == -1 && normOp == ">=" && *dLo <= 0) {
                    return std::nullopt; // unsigned `i >= 0` never terminates!
                }
                if (ivDecl->hasUnknownPackedDim || ivDecl->packedDims.size() != 1 ||
                    !ivDecl->packedDims[0].hasConcreteBounds()) {
                    return std::nullopt;
                }
                const long long width = ivDecl->packedDims[0].defaultHi - ivDecl->packedDims[0].defaultLo + 1;
                if (width <= 0 || width >= 31) {
                    // 31+ bit unsigned still fails `>= 0`, already handled above; ok for ascending small bounds
                } else {
                    const long long maxRepr = (1LL << width) - 1;
                    // For ascending loop to terminate cleanly without wrapping:
                    // termination value `hi + 1` must be representable (or `hi` strictly < maxRepr)
                    // AND bound must be concrete (cannot guarantee no wrap for arbitrary parameter overrides!)
                    if (!hi.isConcrete() || !lo.isConcrete()) return std::nullopt;
                    if (*dLo < 0 || *dHi >= maxRepr) return std::nullopt;
                }
            }
        }
    }

    ActiveResetLoop loop;
    loop.varName = iv;
    loop.lo = std::move(lo);
    loop.hi = std::move(hi);
    loop.defaultLo = *dLo;
    loop.defaultHi = *dHi;
    loop.step = stepDir;
    return loop;
}

// Sound hazard check on a `for` loop body `[bodyBegin, bodyEnd)`:
// Rejects any `break`, `continue`, `disable`, `return`, or mutation of `iv` anywhere in the body.
inline bool resetForBodyIsHazardFree(const std::vector<parser::HdlToken>& tokens,
                                     std::size_t bodyBegin,
                                     std::size_t bodyEnd,
                                     const std::string& iv) {
    for (std::size_t k = bodyBegin; k < bodyEnd; ++k) {
        const auto& t = tokens[k].text;
        if (t == "break" || t == "continue" || t == "disable" || t == "return") {
            return false;
        }
        if (t == iv) {
            if (k + 1 < bodyEnd) {
                const auto& nx = tokens[k + 1].text;
                if (nx == "=" || nx == "<=" || nx == "+=" || nx == "-=" ||
                    nx == "*=" || nx == "/=" || nx == "++" || nx == "--") {
                    return false;
                }
                if (k + 2 < bodyEnd) {
                    const auto& nx2 = tokens[k + 2].text;
                    const bool splitMut =
                        (nx == "+" && nx2 == "+") || (nx == "-" && nx2 == "-") ||
                        ((nx == "+" || nx == "-" || nx == "*" || nx == "/" || nx == "%" ||
                          nx == "&" || nx == "|" || nx == "^" || nx == "<<" || nx == ">>") &&
                         nx2 == "=");
                    if (splitMut) return false;
                }
            }
            if (k > bodyBegin && (tokens[k - 1].text == "++" || tokens[k - 1].text == "--")) {
                return false;
            }
            if (k >= bodyBegin + 2 &&
                ((tokens[k - 2].text == "+" && tokens[k - 1].text == "+") ||
                 (tokens[k - 2].text == "-" && tokens[k - 1].text == "-"))) {
                return false;
            }
            // Also check if `iv` appears on the LHS of a concatenation `{..., iv, ...} =`
            if (k > bodyBegin && (tokens[k - 1].text == "{" || tokens[k - 1].text == ",")) {
                std::size_t scan = k + 1;
                int cd = 1;
                while (scan < bodyEnd && cd > 0) {
                    if (tokens[scan].text == "{") ++cd;
                    else if (tokens[scan].text == "}") --cd;
                    else if (tokens[scan].text == ";") break;
                    ++scan;
                }
                if (cd == 0 && scan < bodyEnd && (tokens[scan].text == "=" || tokens[scan].text == "<=")) {
                    return false;
                }
            }
        }
    }
    return true;
}

// Match an affine index expression in `tokens[a..b)` against at most ONE active loop variable:
// Supports `c`, `iv`, `iv + c`, `c + iv`, `iv - c`, `c - iv` (with `c` any valid ResetSymExpr).
struct MatchedLoopIndex {
    int loopIdx{-1}; // -1 means pure constant/symbolic (no loop var)
    ResetSymExpr lo;
    ResetSymExpr hi;
};

inline std::optional<MatchedLoopIndex> matchResetLoopIndexExpr(
    const std::vector<parser::HdlToken>& tokens,
    std::size_t a,
    std::size_t b,
    const std::vector<ActiveResetLoop>& activeLoops,
    const ResetModuleScopeInfo& modInfo,
    std::size_t evalPos) {
    // Strip outer balanced parens
    while (a < b && tokens[a].text == "(" && tokens[b - 1].text == ")") {
        int d = 0; bool wraps = true;
        for (std::size_t k = a; k < b; ++k) {
            if (tokens[k].text == "(") ++d;
            else if (tokens[k].text == ")") --d;
            if (d == 0 && k + 1 < b) { wraps = false; break; }
        }
        if (!wraps || d != 0) break;
        ++a; --b;
    }
    if (a >= b) return std::nullopt;

    // Build visible symEnv/defEnv
    std::map<std::string, ResetSymExpr> symEnv;
    std::map<std::string, long long> defEnv;
    {
        std::vector<const ResetScopedParam*> visible;
        for (const auto& sp : modInfo.scopedParams) {
            if (sp.declPos <= evalPos && evalPos >= sp.scopeBegin && evalPos <= sp.scopeEnd) {
                visible.push_back(&sp);
            }
        }
        std::stable_sort(visible.begin(), visible.end(), [](const ResetScopedParam* x, const ResetScopedParam* y) {
            const auto sx = x->scopeEnd - x->scopeBegin;
            const auto sy = y->scopeEnd - y->scopeBegin;
            if (sx != sy) return sx > sy;
            return x->declPos < y->declPos;
        });
        for (const auto* sp : visible) {
            if (sp->symExpr) symEnv[sp->name] = *sp->symExpr;
            if (sp->defaultValue) defEnv[sp->name] = *sp->defaultValue;
        }
    }
    std::map<std::string, long long> localAtomDefs = modInfo.atomDefaultValues;

    // Inject active loop variables as unique temporary atoms `__iv_<idx>`
    std::map<std::string, int> ivToIdx;
    for (std::size_t i = 0; i < activeLoops.size(); ++i) {
        const std::string tag = "__fpga_reset_iv_" + std::to_string(i);
        symEnv[activeLoops[i].varName] = ResetSymExpr::fromAtom(tag);
        ivToIdx[tag] = static_cast<int>(i);
    }

    const auto expr = evalResetSymExpr(tokens, a, b, symEnv, defEnv, &localAtomDefs);
    if (!expr) return std::nullopt;

    // Verify at most ONE active loop variable appears, with coefficient +1 or -1!
    int usedLoop = -1;
    long long usedCoeff = 0;
    ResetSymExpr basePart = *expr;
    for (const auto& [atom, coeff] : expr->terms) {
        if (const auto it = ivToIdx.find(atom); it != ivToIdx.end()) {
            if (usedLoop != -1) return std::nullopt; // combines two loop vars (e.g. i + j)
            if (coeff != 1 && coeff != -1) return std::nullopt; // non-unit stride (e.g. 2*i)
            usedLoop = it->second;
            usedCoeff = coeff;
            basePart.terms.erase(atom);
        }
    }

    MatchedLoopIndex res;
    res.loopIdx = usedLoop;
    if (usedLoop == -1) {
        res.lo = *expr;
        res.hi = *expr;
        return res;
    }
    const auto& lp = activeLoops[static_cast<std::size_t>(usedLoop)];
    if (usedCoeff == 1) {
        const auto lo = ResetSymExpr::add(basePart, lp.lo);
        const auto hi = ResetSymExpr::add(basePart, lp.hi);
        if (!lo || !hi) return std::nullopt;
        res.lo = *lo;
        res.hi = *hi;
    } else { // usedCoeff == -1: basePart - iv maps [lp.lo, lp.hi] -> [basePart - lp.hi, basePart - lp.lo]
        const auto lo = ResetSymExpr::sub(basePart, lp.hi);
        const auto hi = ResetSymExpr::sub(basePart, lp.lo);
        if (!lo || !hi) return std::nullopt;
        res.lo = *lo;
        res.hi = *hi;
    }
    return res;
}

// Match an indexed part-select `[base +: width]` or `[base -: width]` against at most ONE loop var:
// Requires concrete `width > 0` and contiguous unit-tile stride (`coeff == +width` or `-width`, or pure const).
inline std::optional<MatchedLoopIndex> matchResetLoopPartSelect(
    const std::vector<parser::HdlToken>& tokens,
    std::size_t baseA, std::size_t baseB,
    std::string_view sepKind,
    std::size_t rhsA, std::size_t rhsB,
    const std::vector<ActiveResetLoop>& activeLoops,
    const ResetModuleScopeInfo& modInfo,
    std::size_t evalPos) {

    std::map<std::string, ResetSymExpr> symEnv;
    std::map<std::string, long long> defEnv;
    {
        std::vector<const ResetScopedParam*> visible;
        for (const auto& sp : modInfo.scopedParams) {
            if (sp.declPos <= evalPos && evalPos >= sp.scopeBegin && evalPos <= sp.scopeEnd) {
                visible.push_back(&sp);
            }
        }
        std::stable_sort(visible.begin(), visible.end(), [](const ResetScopedParam* x, const ResetScopedParam* y) {
            const auto sx = x->scopeEnd - x->scopeBegin;
            const auto sy = y->scopeEnd - y->scopeBegin;
            if (sx != sy) return sx > sy;
            return x->declPos < y->declPos;
        });
        for (const auto* sp : visible) {
            if (sp->symExpr) symEnv[sp->name] = *sp->symExpr;
            if (sp->defaultValue) defEnv[sp->name] = *sp->defaultValue;
        }
    }
    std::map<std::string, long long> localAtomDefs = modInfo.atomDefaultValues;

    if (sepKind == ":") {
        // Constant/symbolic slice `[lhs : rhs]` (must NOT depend on loop variable unless trivial)
        const auto l = evalResetSymExpr(tokens, baseA, baseB, symEnv, defEnv, &localAtomDefs);
        const auto r = evalResetSymExpr(tokens, rhsA, rhsB, symEnv, defEnv, &localAtomDefs);
        if (!l || !r) return std::nullopt;
        ResetModuleScopeInfo evalCtx = modInfo;
        for (const auto& [dn, dv] : defEnv) evalCtx.defaultParamValues[dn] = dv;
        evalCtx.atomDefaultValues = localAtomDefs;
        const auto rng = makeResetSymRange(*l, *r, evalCtx);
        if (!rng.valid) return std::nullopt;
        return MatchedLoopIndex{-1, rng.lo, rng.hi};
    }

    // Indexed part-select `+: width` or `-: width`: width must be a concrete positive constant
    const auto wExpr = evalResetSymExpr(tokens, rhsA, rhsB, symEnv, defEnv, &localAtomDefs);
    if (!wExpr || !wExpr->isConcrete() || wExpr->constant <= 0 || wExpr->constant > 4096) {
        return std::nullopt;
    }
    const long long W = wExpr->constant;

    std::map<std::string, int> ivToIdx;
    for (std::size_t i = 0; i < activeLoops.size(); ++i) {
        const std::string tag = "__fpga_reset_iv_" + std::to_string(i);
        symEnv[activeLoops[i].varName] = ResetSymExpr::fromAtom(tag);
        ivToIdx[tag] = static_cast<int>(i);
    }
    const auto baseExpr = evalResetSymExpr(tokens, baseA, baseB, symEnv, defEnv, &localAtomDefs);
    if (!baseExpr) return std::nullopt;

    int usedLoop = -1;
    long long usedCoeff = 0;
    ResetSymExpr offsetPart = *baseExpr;
    for (const auto& [atom, coeff] : baseExpr->terms) {
        if (const auto it = ivToIdx.find(atom); it != ivToIdx.end()) {
            if (usedLoop != -1) return std::nullopt;
            if (std::abs(coeff) > W || coeff == 0) return std::nullopt; // gap if |stride| > W!
            usedLoop = it->second;
            usedCoeff = coeff;
            offsetPart.terms.erase(atom);
        }
    }

    if (usedLoop == -1) {
        if (sepKind == "+:") {
            const auto hi = ResetSymExpr::add(offsetPart, ResetSymExpr::fromConst(W - 1));
            if (!hi) return std::nullopt;
            return MatchedLoopIndex{-1, offsetPart, *hi};
        }
        const auto lo = ResetSymExpr::sub(offsetPart, ResetSymExpr::fromConst(W - 1));
        if (!lo) return std::nullopt;
        return MatchedLoopIndex{-1, *lo, offsetPart};
    }

    const auto& lp = activeLoops[static_cast<std::size_t>(usedLoop)];
    // Contiguous tiling guaranteed because 1 <= |usedCoeff| <= W!
    const auto sLo = ResetSymExpr::mul(usedCoeff > 0 ? lp.lo : lp.hi, ResetSymExpr::fromConst(usedCoeff));
    const auto sHi = ResetSymExpr::mul(usedCoeff > 0 ? lp.hi : lp.lo, ResetSymExpr::fromConst(usedCoeff));
    if (!sLo || !sHi) return std::nullopt;
    const auto minBase = ResetSymExpr::add(offsetPart, *sLo);
    const auto maxBase = ResetSymExpr::add(offsetPart, *sHi);
    if (!minBase || !maxBase) return std::nullopt;

    if (sepKind == "+:") {
        const auto hi = ResetSymExpr::add(*maxBase, ResetSymExpr::fromConst(W - 1));
        if (!hi) return std::nullopt;
        return MatchedLoopIndex{usedLoop, *minBase, *hi};
    }
    const auto lo = ResetSymExpr::sub(*minBase, ResetSymExpr::fromConst(W - 1));
    if (!lo) return std::nullopt;
    return MatchedLoopIndex{usedLoop, *lo, *maxBase};
}

} // namespace fpga::analysis::detail
