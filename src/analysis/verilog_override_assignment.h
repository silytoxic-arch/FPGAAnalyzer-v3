#pragma once

#include "analysis/verilog_param_envs.h"
#include "parser/design_parser.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstddef>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace fpga::analysis::detail {

class VerilogOverrideAssignments {
public:
    explicit VerilogOverrideAssignments(const std::vector<parser::HdlToken>& tokens,
                                        const VerilogProjectParamEnvs* projectEnvs = nullptr)
        : tokens_(tokens), projectEnvs_(projectEnvs) {}

    [[nodiscard]] std::vector<std::size_t> find() {
        std::optional<VerilogProjectParamEnvs> localEnvs;
        const VerilogProjectParamEnvs* envs = projectEnvs_;
        if (!envs) {
            localEnvs = VerilogProjectParamEnvs::build({&tokens_});
            envs = &*localEnvs;
        }
        std::set<std::size_t> unionFound;
        for (std::size_t m = 0; m < tokens_.size(); ++m) {
            if (tokens_[m].text != "module" && tokens_[m].text != "macromodule") continue;
            std::size_t nameIdx = m + 1;
            if (nameIdx < tokens_.size() &&
                (tokens_[nameIdx].text == "automatic" || tokens_[nameIdx].text == "static")) {
                ++nameIdx;
            }
            const std::string modName =
                (nameIdx < tokens_.size() && tokens_[nameIdx].kind == parser::HdlTokenKind::Identifier)
                    ? tokens_[nameIdx].text
                    : std::string{};
            std::size_t mEnd = m + 1;
            while (mEnd < tokens_.size() && tokens_[mEnd].text != "endmodule") ++mEnd;

            if (!modName.empty() && envs->isUnreachableFromTop(modName)) {
                m = mEnd;
                continue;
            }
            const auto& activeEnvs = envs->envsFor(modName);
            for (const auto& env : activeEnvs) {
                ModuleScope scope = buildModuleScope(m, mEnd, env);
                currentModuleScope_ = &scope;
                found_.clear();
                for (std::size_t i = m + 1; i < mEnd; ++i) {
                    const auto& word = tokens_[i].text;
                    std::size_t body = mEnd;
                    if (word == "always") {
                        if (i + 1 >= mEnd || tokens_[i + 1].text != "@") continue;
                        body = i + 2;
                        if (body >= mEnd) continue;
                        if (tokens_[body].text == "(") {
                            body = afterBalanced(body, "(", ")");
                        } else if (tokens_[body].text == "*") {
                            ++body;
                        } else {
                            continue;
                        }
                    } else if (word == "always_comb" || word == "always_latch") {
                        body = i + 1;
                    } else if (word == "always_ff") {
                        body = i + 1;
                        if (body < mEnd && tokens_[body].text == "@") {
                            ++body;
                            if (body < mEnd && tokens_[body].text == "(") {
                                body = afterBalanced(body, "(", ")");
                            } else if (body < mEnd && tokens_[body].text == "*") {
                                ++body;
                            } else {
                                continue;
                            }
                        }
                    } else {
                        continue;
                    }
                    if (body >= mEnd) continue;
                    PathState state;
                    ConditionGuard activeGuard;
                    std::vector<BranchStep> branchSteps;
                    const auto after = statement(body, state, activeGuard, branchSteps, 0);
                    if (after > body && after <= mEnd) i = after - 1;
                }
                for (const auto idx : found_) unionFound.insert(idx);
                currentModuleScope_ = nullptr;
            }
            m = mEnd;
        }
        return {unionFound.begin(), unionFound.end()};
    }

private:
    struct BitInterval {
        std::int64_t lo{0};
        std::int64_t hi{0};
    };

    struct SignalType {
        int width{1};
        bool isSigned{false};
        int lsb{0};
        int msb{0};
        bool descending{true};

        int toPhysicalOffset(int logicalIdx) const {
            if (descending) return logicalIdx - lsb;
            return lsb - logicalIdx;
        }
    };

    struct ModuleScope {
        std::size_t begin{0};
        std::size_t end{0};
        std::map<std::string, std::int64_t> params;
        std::map<std::string, SignalType> signalTypes;
        std::map<std::string, std::pair<std::size_t, std::size_t>> wireExprs;
        std::map<std::string, int> wireDriverCount;
        std::set<std::string> proceduralTargets;
    };

    // Bit-vector expression AST for exact IEEE 1800 condition & index semantics (R-10-5).
    enum class ExprKind {
        Const,
        Var,
        Slice,      // constant or dynamic bit/part-select of arbitrary lhs expression
        Concat,     // {e1, e2, ...} or replication {N{e1, ...}}
        Cast,       // $signed(lhs) or $unsigned(lhs)
        AssignCast, // assignment/wire truncation to (width, isSigned)
        Unary,
        Binary,
        Ternary,
        Unknown
    };

    struct ExprNode {
        ExprKind kind{ExprKind::Unknown};
        std::uint64_t constVal{0};
        int width{1};          // declared/literal width (>0); 0 means unsized decimal literal (32-bit self-width)
        bool isSigned{false};
        bool sized{false};
        bool isFillAllOnes{false}; // true for unsized SystemVerilog '1 fill literal
        int sliceLo{0};        // for static ExprKind::Slice: physical bit range [sliceLo..sliceHi]
        int sliceHi{0};
        bool sliceDynamic{false};
        bool sliceUp{true};    // +: vs -: for dynamic indexed part-select
        int sliceBaseLsb{0};
        bool sliceDescending{true};
        int repeatCount{1};    // for ExprKind::Concat replication {N{...}}
        std::string varKey;    // versioned atom e.g. "tag@0"
        std::string baseSig;   // base signal name
        std::string op;        // unary: "!", "~", "+", "-", "|", "&", "^", "~|", "~&", "~^", "^~"
                               // binary: "&&", "||", "&", "|", "^", "^~", "~^", "+", "-", "*", "/", "%",
                               //         "<<", ">>", "<<<", ">>>", "==", "!=", "<", "<=", ">", ">="
                               // cast: "$signed", "$unsigned"
        std::shared_ptr<ExprNode> cond;   // for Ternary or dynamic Slice index
        std::shared_ptr<ExprNode> lhs;
        std::shared_ptr<ExprNode> rhs;
        std::vector<std::shared_ptr<ExprNode>> children; // for Concat
    };

    struct EvalBV {
        std::uint64_t val{0};
        int width{1};
        bool isSigned{false};
        bool sized{true};
        bool valid{true}; // false on divide/modulo-by-zero or out-of-range unknown
    };

    static std::uint64_t widthMask(int w) {
        if (w <= 0 || w >= 64) return ~std::uint64_t{0};
        return (std::uint64_t{1} << w) - 1ULL;
    }

    static std::int64_t signExtend(std::uint64_t v, int w) {
        if (w <= 0 || w >= 64) return static_cast<std::int64_t>(v);
        const std::uint64_t m = widthMask(w);
        v &= m;
        const std::uint64_t signBit = std::uint64_t{1} << (w - 1);
        if (v & signBit) v |= ~m;
        return static_cast<std::int64_t>(v);
    }

    static std::uint64_t extendToWidth(std::uint64_t v, int fromW, bool signExt, int toW) {
        const std::uint64_t masked = v & widthMask(fromW);
        if (toW <= fromW) return masked & widthMask(toW);
        if (signExt) {
            return static_cast<std::uint64_t>(signExtend(masked, fromW)) & widthMask(toW);
        }
        return masked & widthMask(toW);
    }

    static bool isReductionOp(const std::string& op) {
        return op == "|" || op == "&" || op == "^" ||
               op == "~|" || op == "~&" || op == "~^" || op == "^~";
    }

    static bool isShiftOp(const std::string& op) {
        return op == "<<" || op == ">>" || op == "<<<" || op == ">>>";
    }

    static bool isCompareOp(const std::string& op) {
        return op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=";
    }

    static int selfWidth(const std::shared_ptr<ExprNode>& n) {
        if (!n) return 1;
        switch (n->kind) {
            case ExprKind::Const:
                if (n->isFillAllOnes) return 1;
                return n->width > 0 ? n->width : 32;
            case ExprKind::Var:
                return std::max(1, n->width);
            case ExprKind::Slice:
                return std::max(1, n->width);
            case ExprKind::Concat:
                return std::max(1, n->width);
            case ExprKind::Cast:
                return selfWidth(n->lhs);
            case ExprKind::AssignCast:
                return std::max(1, n->width);
            case ExprKind::Unary:
                if (n->op == "!" || isReductionOp(n->op)) return 1;
                return selfWidth(n->lhs);
            case ExprKind::Binary:
                if (n->op == "&&" || n->op == "||" || isCompareOp(n->op)) return 1;
                if (isShiftOp(n->op)) return selfWidth(n->lhs);
                return std::max(selfWidth(n->lhs), selfWidth(n->rhs));
            case ExprKind::Ternary:
                return std::max(selfWidth(n->lhs), selfWidth(n->rhs));
            case ExprKind::Unknown:
                return 1;
        }
        return 1;
    }

    static bool exprIsSigned(const std::shared_ptr<ExprNode>& n) {
        if (!n) return false;
        switch (n->kind) {
            case ExprKind::Const: return n->isSigned;
            case ExprKind::Var: return n->isSigned;
            case ExprKind::Slice: return false;  // IEEE 1800: bit/part-selects are always unsigned
            case ExprKind::Concat: return false; // IEEE 1800: concatenations/replications are always unsigned
            case ExprKind::Cast: return n->op == "$signed";
            case ExprKind::AssignCast: return n->isSigned;
            case ExprKind::Unary:
                if (n->op == "!" || isReductionOp(n->op)) return false;
                return exprIsSigned(n->lhs);
            case ExprKind::Binary:
                if (n->op == "&&" || n->op == "||" || isCompareOp(n->op)) return false;
                if (isShiftOp(n->op)) return exprIsSigned(n->lhs);
                return exprIsSigned(n->lhs) && exprIsSigned(n->rhs);
            case ExprKind::Ternary:
                return exprIsSigned(n->lhs) && exprIsSigned(n->rhs);
            case ExprKind::Unknown:
                return false;
        }
        return false;
    }

    static bool exprContainsUnknown(const std::shared_ptr<ExprNode>& n) {
        if (!n || n->kind == ExprKind::Unknown) return true;
        if (n->cond && exprContainsUnknown(n->cond)) return true;
        if (n->lhs && exprContainsUnknown(n->lhs)) return true;
        if (n->rhs && exprContainsUnknown(n->rhs)) return true;
        for (const auto& c : n->children) {
            if (exprContainsUnknown(c)) return true;
        }
        return false;
    }

    static void collectExprVars(const std::shared_ptr<ExprNode>& n, std::set<std::string>& out) {
        if (!n) return;
        if (n->kind == ExprKind::Var) out.insert(n->varKey);
        collectExprVars(n->cond, out);
        collectExprVars(n->lhs, out);
        collectExprVars(n->rhs, out);
        for (const auto& c : n->children) collectExprVars(c, out);
    }

    static void collectExprVarInfo(const std::shared_ptr<ExprNode>& n,
                                   std::map<std::string, SignalType>& out) {
        if (!n) return;
        if (n->kind == ExprKind::Var) {
            out[n->varKey] = {std::max(1, n->width), n->isSigned, 0, std::max(0, n->width - 1), true};
        }
        collectExprVarInfo(n->cond, out);
        collectExprVarInfo(n->lhs, out);
        collectExprVarInfo(n->rhs, out);
        for (const auto& c : n->children) collectExprVarInfo(c, out);
    }

    static void collectExprBaseSignals(const std::shared_ptr<ExprNode>& n,
                                       std::set<std::string>& out) {
        if (!n) return;
        if (n->kind == ExprKind::Var && !n->baseSig.empty()) {
            out.insert(n->baseSig);
        }
        collectExprBaseSignals(n->cond, out);
        collectExprBaseSignals(n->lhs, out);
        collectExprBaseSignals(n->rhs, out);
        for (const auto& c : n->children) collectExprBaseSignals(c, out);
    }

    // IEEE 1800 context-determined & self-determined bit-vector evaluator.
    static EvalBV evalAst(const std::shared_ptr<ExprNode>& n,
                          const std::map<std::string, std::uint64_t>& env,
                          int ctxWidth = 0,
                          bool ctxSigned = false) {
        if (!n || n->kind == ExprKind::Unknown) return {0, 1, false, true, false};

        if (n->kind == ExprKind::Const) {
            if (n->isFillAllOnes) {
                const int w = (ctxWidth > 0) ? ctxWidth : 1;
                return {widthMask(w), w, ctxSigned, true, true};
            }
            const int sw = n->width > 0 ? n->width : 32;
            const int w = (ctxWidth > 0) ? std::max(ctxWidth, sw) : sw;
            const bool signExt = (ctxWidth > 0) ? (ctxSigned && n->isSigned) : n->isSigned;
            const std::uint64_t val = extendToWidth(n->constVal, sw, signExt, w);
            return {val, w, signExt, true, true};
        }

        if (n->kind == ExprKind::Var) {
            const auto it = env.find(n->varKey);
            const std::uint64_t raw = (it != env.end()) ? it->second : 0ULL;
            const int sw = std::max(1, n->width);
            const int w = (ctxWidth > 0) ? std::max(ctxWidth, sw) : sw;
            const bool signExt = (ctxWidth > 0) ? (ctxSigned && n->isSigned) : n->isSigned;
            return {extendToWidth(raw, sw, signExt, w), w, signExt, true, true};
        }

        if (n->kind == ExprKind::Cast) {
            // $signed(lhs) / $unsigned(lhs): operand is self-determined; cast sets signedness.
            const auto inner = evalAst(n->lhs, env, 0, false);
            if (!inner.valid) return {0, 1, false, true, false};
            const int sw = inner.width;
            const bool castSigned = (n->op == "$signed");
            const int w = (ctxWidth > 0) ? std::max(ctxWidth, sw) : sw;
            const bool signExt = (ctxWidth > 0) ? (ctxSigned && castSigned) : castSigned;
            return {extendToWidth(inner.val, sw, signExt, w), w, signExt, true, true};
        }

        if (n->kind == ExprKind::AssignCast) {
            // Assignment/wire truncation: RHS evaluates in max(targetW, selfW(rhs)) with rhs signedness,
            // truncates to targetW, then subsequent reads see (targetW, targetSigned).
            const int targetW = std::max(1, n->width);
            const int rhsCtxW = std::max(targetW, selfWidth(n->lhs));
            const bool rhsSg = exprIsSigned(n->lhs);
            const auto rhsVal = evalAst(n->lhs, env, rhsCtxW, rhsSg);
            if (!rhsVal.valid) return {0, 1, false, true, false};
            const std::uint64_t truncVal = rhsVal.val & widthMask(targetW);
            const int outW = (ctxWidth > 0) ? std::max(ctxWidth, targetW) : targetW;
            const bool signExt = (ctxWidth > 0) ? (ctxSigned && n->isSigned) : n->isSigned;
            return {extendToWidth(truncVal, targetW, signExt, outW), outW, signExt, true, true};
        }

        if (n->kind == ExprKind::Slice) {
            const auto base = evalAst(n->lhs, env, 0, false);
            if (!base.valid) return {0, 1, false, true, false};
            const int sw = std::max(1, n->width);
            std::int64_t physLo = n->sliceLo;
            if (n->sliceDynamic) {
                const auto idxVal = evalAst(n->cond, env, 0, false);
                if (!idxVal.valid) return {0, 1, false, true, false};
                const std::int64_t logicalBase = idxVal.isSigned
                    ? signExtend(idxVal.val, idxVal.width)
                    : static_cast<std::int64_t>(idxVal.val & widthMask(idxVal.width));
                const std::int64_t logicalLo = n->sliceUp ? logicalBase : (logicalBase - sw + 1);
                physLo = n->sliceDescending ? (logicalLo - n->sliceBaseLsb)
                                            : (n->sliceBaseLsb - (logicalLo + sw - 1));
            }
            std::uint64_t sliced = 0ULL;
            if (physLo >= 0 && physLo < 64) {
                sliced = ((base.val & widthMask(base.width)) >> physLo) & widthMask(sw);
            } else if (physLo < 0 && physLo + sw > 0) {
                // Partially below bit 0: out-of-range bits become 0 (conservative for 2-state)
                const int shiftLeft = static_cast<int>(-physLo);
                if (shiftLeft < 64) {
                    sliced = ((base.val & widthMask(base.width)) << shiftLeft) & widthMask(sw);
                }
            }
            const int w = (ctxWidth > 0) ? std::max(ctxWidth, sw) : sw;
            // Bit/part-selects are always unsigned -> zero-extend to w.
            return {extendToWidth(sliced, sw, false, w), w, false, true, true};
        }

        if (n->kind == ExprKind::Concat) {
            std::uint64_t chunk = 0ULL;
            int chunkW = 0;
            for (const auto& ch : n->children) {
                const auto cv = evalAst(ch, env, 0, false); // IEEE 1800: self-determined operands!
                if (!cv.valid) return {0, 1, false, true, false};
                if (chunkW + cv.width > 64) return {0, 1, false, true, false};
                if (cv.width < 64) chunk = (chunk << cv.width) | (cv.val & widthMask(cv.width));
                else chunk = cv.val;
                chunkW += cv.width;
            }
            std::uint64_t acc = 0ULL;
            int totalW = 0;
            const int reps = std::max(1, n->repeatCount);
            for (int r = 0; r < reps; ++r) {
                if (totalW + chunkW > 64) return {0, 1, false, true, false};
                if (chunkW < 64) acc = (acc << chunkW) | (chunk & widthMask(chunkW));
                else acc = chunk;
                totalW += chunkW;
            }
            if (totalW <= 0) return {0, 1, false, true, false};
            const int w = (ctxWidth > 0) ? std::max(ctxWidth, totalW) : totalW;
            // Concatenation is ALWAYS unsigned -> zero-extend.
            return {extendToWidth(acc, totalW, false, w), w, false, true, true};
        }

        if (n->kind == ExprKind::Ternary) {
            const auto c = evalAst(n->cond, env, 0, false);
            if (!c.valid) return {0, 1, false, true, false};
            const int armSelfW = std::max(selfWidth(n->lhs), selfWidth(n->rhs));
            const int w = (ctxWidth > 0) ? std::max(ctxWidth, armSelfW) : armSelfW;
            const bool sg = (ctxWidth > 0 ? ctxSigned : true) &&
                            exprIsSigned(n->lhs) && exprIsSigned(n->rhs);
            return (c.val != 0) ? evalAst(n->lhs, env, w, sg) : evalAst(n->rhs, env, w, sg);
        }

        if (n->kind == ExprKind::Unary) {
            if (n->op == "!") {
                const auto a = evalAst(n->lhs, env, 0, false);
                if (!a.valid) return {0, 1, false, true, false};
                const std::uint64_t bit = (a.val == 0) ? 1ULL : 0ULL;
                const int w = (ctxWidth > 0) ? ctxWidth : 1;
                return {bit & widthMask(w), w, false, true, true};
            }
            if (isReductionOp(n->op)) {
                const auto a = evalAst(n->lhs, env, 0, false);
                if (!a.valid) return {0, 1, false, true, false};
                const std::uint64_t mask = widthMask(a.width);
                const std::uint64_t bits = a.val & mask;
                std::uint64_t bit = 0ULL;
                if (n->op == "|") bit = (bits != 0) ? 1ULL : 0ULL;
                else if (n->op == "~|") bit = (bits == 0) ? 1ULL : 0ULL;
                else if (n->op == "&") bit = (bits == mask) ? 1ULL : 0ULL;
                else if (n->op == "~&") bit = (bits != mask) ? 1ULL : 0ULL;
                else {
                    std::uint64_t parity = 0ULL;
                    for (std::uint64_t x = bits; x != 0; x &= (x - 1)) parity ^= 1ULL;
                    bit = (n->op == "^") ? parity : (parity ^ 1ULL);
                }
                const int w = (ctxWidth > 0) ? ctxWidth : 1;
                return {bit & widthMask(w), w, false, true, true};
            }
            const int sw = selfWidth(n->lhs);
            const int w = (ctxWidth > 0) ? std::max(ctxWidth, sw) : sw;
            const bool sg = (ctxWidth > 0 ? ctxSigned : true) && exprIsSigned(n->lhs);
            const auto a = evalAst(n->lhs, env, w, sg);
            if (!a.valid) return {0, 1, false, true, false};
            if (n->op == "~") return {(~a.val) & widthMask(w), w, sg, true, true};
            if (n->op == "-") return {(0ULL - a.val) & widthMask(w), w, sg, true, true};
            return {a.val & widthMask(w), w, sg, true, true};
        }

        if (n->kind == ExprKind::Binary) {
            if (n->op == "&&") {
                const auto a = evalAst(n->lhs, env, 0, false);
                if (!a.valid) return {0, 1, false, true, false};
                if (a.val == 0) return {0ULL, (ctxWidth > 0) ? ctxWidth : 1, false, true, true};
                const auto b = evalAst(n->rhs, env, 0, false);
                if (!b.valid) return {0, 1, false, true, false};
                return {(b.val != 0) ? 1ULL : 0ULL, (ctxWidth > 0) ? ctxWidth : 1, false, true, true};
            }
            if (n->op == "||") {
                const auto a = evalAst(n->lhs, env, 0, false);
                if (!a.valid) return {0, 1, false, true, false};
                if (a.val != 0) return {1ULL, (ctxWidth > 0) ? ctxWidth : 1, false, true, true};
                const auto b = evalAst(n->rhs, env, 0, false);
                if (!b.valid) return {0, 1, false, true, false};
                return {(b.val != 0) ? 1ULL : 0ULL, (ctxWidth > 0) ? ctxWidth : 1, false, true, true};
            }
            if (isCompareOp(n->op)) {
                const int opW = std::max(selfWidth(n->lhs), selfWidth(n->rhs));
                const bool opSigned = exprIsSigned(n->lhs) && exprIsSigned(n->rhs);
                const auto a = evalAst(n->lhs, env, opW, opSigned);
                const auto b = evalAst(n->rhs, env, opW, opSigned);
                if (!a.valid || !b.valid) return {0, 1, false, true, false};
                const std::uint64_t av = a.val & widthMask(opW);
                const std::uint64_t bv = b.val & widthMask(opW);
                bool res = false;
                if (n->op == "==") res = (av == bv);
                else if (n->op == "!=") res = (av != bv);
                else if (opSigned) {
                    const auto sa = signExtend(av, opW);
                    const auto sb = signExtend(bv, opW);
                    if (n->op == "<") res = sa < sb;
                    else if (n->op == "<=") res = sa <= sb;
                    else if (n->op == ">") res = sa > sb;
                    else res = sa >= sb;
                } else {
                    if (n->op == "<") res = av < bv;
                    else if (n->op == "<=") res = av <= bv;
                    else if (n->op == ">") res = av > bv;
                    else res = av >= bv;
                }
                const int outW = (ctxWidth > 0) ? ctxWidth : 1;
                return {res ? 1ULL : 0ULL, outW, false, true, true};
            }
            if (isShiftOp(n->op)) {
                // IEEE 1800: shift LHS inherits context width & signedness; RHS is self-determined unsigned!
                const int sw = selfWidth(n->lhs);
                const int w = (ctxWidth > 0) ? std::max(ctxWidth, sw) : sw;
                const bool sg = (ctxWidth > 0 ? ctxSigned : true) && exprIsSigned(n->lhs);
                const auto a = evalAst(n->lhs, env, w, sg);
                const auto b = evalAst(n->rhs, env, 0, false);
                if (!a.valid || !b.valid) return {0, 1, false, true, false};
                const std::uint64_t av = a.val & widthMask(w);
                const std::uint64_t amt = b.val & widthMask(b.width);
                std::uint64_t outVal = 0ULL;
                if (n->op == "<<" || n->op == "<<<") {
                    outVal = (amt >= static_cast<std::uint64_t>(w)) ? 0ULL : ((av << amt) & widthMask(w));
                } else if (n->op == ">>" || !sg) {
                    outVal = (amt >= static_cast<std::uint64_t>(w)) ? 0ULL : (av >> amt);
                } else {
                    // Arithmetic right shift `>>>` on signed operand
                    const std::int64_t sa = signExtend(av, w);
                    if (amt >= static_cast<std::uint64_t>(w)) {
                        outVal = (sa < 0) ? widthMask(w) : 0ULL;
                    } else {
                        outVal = static_cast<std::uint64_t>(sa >> amt) & widthMask(w);
                    }
                }
                return {outVal, w, sg, true, true};
            }

            // Context-determined arithmetic/bitwise ops: &, |, ^, ^~, ~^, +, -, *, /, %
            const int opSelfW = std::max(selfWidth(n->lhs), selfWidth(n->rhs));
            const int w = (ctxWidth > 0) ? std::max(ctxWidth, opSelfW) : opSelfW;
            const bool sg = (ctxWidth > 0 ? ctxSigned : true) &&
                            exprIsSigned(n->lhs) && exprIsSigned(n->rhs);
            const auto a = evalAst(n->lhs, env, w, sg);
            const auto b = evalAst(n->rhs, env, w, sg);
            if (!a.valid || !b.valid) return {0, 1, false, true, false};
            const std::uint64_t av = a.val & widthMask(w);
            const std::uint64_t bv = b.val & widthMask(w);

            if (n->op == "&") return {(av & bv) & widthMask(w), w, sg, true, true};
            if (n->op == "|") return {(av | bv) & widthMask(w), w, sg, true, true};
            if (n->op == "^") return {(av ^ bv) & widthMask(w), w, sg, true, true};
            if (n->op == "^~" || n->op == "~^") return {(~(av ^ bv)) & widthMask(w), w, sg, true, true};
            if (n->op == "+") return {(av + bv) & widthMask(w), w, sg, true, true};
            if (n->op == "-") return {(av - bv) & widthMask(w), w, sg, true, true};
            if (n->op == "*") return {(av * bv) & widthMask(w), w, sg, true, true};
            if (n->op == "/" || n->op == "%") {
                if (bv == 0ULL) return {0ULL, w, sg, true, false}; // div/mod by 0 -> X (invalid)
                if (sg) {
                    const std::int64_t sa = signExtend(av, w);
                    const std::int64_t sb = signExtend(bv, w);
                    if (sb == 0) return {0ULL, w, sg, true, false};
                    if (sa == std::numeric_limits<std::int64_t>::min() && sb == -1) {
                        const std::uint64_t res = (n->op == "/") ? av : 0ULL;
                        return {res & widthMask(w), w, sg, true, true};
                    }
                    const std::int64_t q = (n->op == "/") ? (sa / sb) : (sa % sb);
                    return {static_cast<std::uint64_t>(q) & widthMask(w), w, sg, true, true};
                }
                const std::uint64_t res = (n->op == "/") ? (av / bv) : (av % bv);
                return {res & widthMask(w), w, sg, true, true};
            }
        }
        return {0ULL, 1, false, true, false};
    }

    enum class GuardRelation {
        Disjoint,
        Intersect,
        Unknown
    };

    struct ConditionGuard {
        bool contradictory{false};
        bool hasUnknown{false};
        std::vector<std::shared_ptr<ExprNode>> clauses;
        std::set<std::string> referencedSignals;

        bool empty() const { return clauses.empty() && !contradictory && !hasUnknown; }

        void addClause(const std::shared_ptr<ExprNode>& node) {
            if (!node || exprContainsUnknown(node)) {
                hasUnknown = true;
                return;
            }
            clauses.push_back(node);
            collectExprBaseSignals(node, referencedSignals);
        }

        void mergeFrom(const ConditionGuard& other) {
            if (other.contradictory) contradictory = true;
            if (other.hasUnknown) hasUnknown = true;
            for (const auto& c : other.clauses) clauses.push_back(c);
            referencedSignals.insert(other.referencedSignals.begin(), other.referencedSignals.end());
        }

        bool mentionsAny(const std::set<std::string>& modified) const {
            for (const auto& s : modified) {
                if (referencedSignals.contains(s)) return true;
            }
            return false;
        }

        // Wide-variable symbolic interval + mask + exclusion + candidate-set extractor.
        struct WideDomain {
            bool valid{true};
            std::int64_t lo{0};
            std::int64_t hi{std::numeric_limits<std::int64_t>::max()};
            std::set<std::int64_t> excluded;
            std::uint64_t reqMask{0};
            std::uint64_t reqVal{0};
            std::optional<std::set<std::uint64_t>> explicitCandidates; // sound finite superset of raw bit-patterns

            void intersectCandidates(const std::set<std::uint64_t>& cands) {
                if (!explicitCandidates) {
                    explicitCandidates = cands;
                    return;
                }
                std::set<std::uint64_t> merged;
                for (const auto v : *explicitCandidates) {
                    if (cands.contains(v)) merged.insert(v);
                }
                explicitCandidates = std::move(merged);
            }

            // Try to extract a sound finite set of satisfying raw values from `node` for `varKey`
            // (handles `var == C`, `~var == C`, and disjunctive chains `(var == C1) || (var == C2)`).
            static std::optional<std::set<std::uint64_t>> extractExactVarCandidates(
                const std::shared_ptr<ExprNode>& node,
                const std::string& varKey,
                int width,
                bool isSigned) {
                if (!node) return std::nullopt;
                if (node->kind == ExprKind::Binary && node->op == "||") {
                    const auto lc = extractExactVarCandidates(node->lhs, varKey, width, isSigned);
                    const auto rc = extractExactVarCandidates(node->rhs, varKey, width, isSigned);
                    if (!lc || !rc) return std::nullopt;
                    std::set<std::uint64_t> out = *lc;
                    out.insert(rc->begin(), rc->end());
                    if (out.size() > 4096) return std::nullopt;
                    return out;
                }
                if (node->kind == ExprKind::Binary && node->op == "==") {
                    auto L = node->lhs;
                    auto R = node->rhs;
                    if (L && L->kind == ExprKind::Const && R && R->kind != ExprKind::Const) std::swap(L, R);
                    if (!L || !R || R->kind != ExprKind::Const) return std::nullopt;

                    const int opW = std::max(selfWidth(L), selfWidth(R));
                    const bool opSigned = exprIsSigned(L) && exprIsSigned(R);
                    const std::uint64_t opMask = widthMask(opW);
                    const std::uint64_t mask = widthMask(width);
                    const std::uint64_t cExt = R->isFillAllOnes
                        ? opMask
                        : extendToWidth(R->constVal, R->width > 0 ? R->width : 32, opSigned && R->isSigned, opW);

                    auto checkExtensionFeasible = [&](std::uint64_t targetOpVal, bool srcSigned) -> std::optional<std::uint64_t> {
                        const std::uint64_t low = targetOpVal & mask;
                        if (opW > width) {
                            const std::uint64_t recon = extendToWidth(low, width, opSigned && srcSigned, opW);
                            if ((recon & opMask) != (targetOpVal & opMask)) return std::nullopt;
                        }
                        return low;
                    };

                    if (L->kind == ExprKind::Var && L->varKey == varKey) {
                        std::set<std::uint64_t> out;
                        if (const auto low = checkExtensionFeasible(cExt, isSigned)) out.insert(*low);
                        return out; // empty set means proven UNSAT!
                    }
                    if (L->kind == ExprKind::Cast && (L->op == "$signed" || L->op == "$unsigned") &&
                        L->lhs && L->lhs->kind == ExprKind::Var && L->lhs->varKey == varKey) {
                        std::set<std::uint64_t> out;
                        if (const auto low = checkExtensionFeasible(cExt, L->op == "$signed")) out.insert(*low);
                        return out;
                    }
                    if (L->kind == ExprKind::Unary && L->op == "~" &&
                        L->lhs && L->lhs->kind == ExprKind::Var && L->lhs->varKey == varKey) {
                        const std::uint64_t invOp = (~cExt) & opMask;
                        std::set<std::uint64_t> out;
                        if (const auto low = checkExtensionFeasible(invOp, isSigned)) out.insert(*low);
                        return out;
                    }
                    if (L->kind == ExprKind::Unary && L->op == "-" &&
                        L->lhs && L->lhs->kind == ExprKind::Var && L->lhs->varKey == varKey) {
                        const std::uint64_t negOp = (0ULL - cExt) & opMask;
                        std::set<std::uint64_t> out;
                        if (const auto low = checkExtensionFeasible(negOp, isSigned)) out.insert(*low);
                        return out;
                    }
                }
                return std::nullopt;
            }

            bool applyAtom(const std::shared_ptr<ExprNode>& node, const std::string& varKey, int width, bool isSigned, bool negate) {
                if (!node) return false;
                if (node->kind == ExprKind::Unary && node->op == "!") {
                    return applyAtom(node->lhs, varKey, width, isSigned, !negate);
                }
                if (!negate) {
                    if (const auto cands = extractExactVarCandidates(node, varKey, width, isSigned)) {
                        intersectCandidates(*cands);
                        if (cands->empty()) { lo = 1; hi = 0; }
                        else if (cands->size() == 1) {
                            const auto raw = *cands->begin();
                            const std::int64_t v = isSigned ? signExtend(raw, width) : static_cast<std::int64_t>(raw);
                            lo = std::max(lo, v);
                            hi = std::min(hi, v);
                        }
                        return true;
                    }
                }
                if (node->kind == ExprKind::Var && node->varKey == varKey) {
                    if (!negate) excluded.insert(0);
                    else { lo = std::max<std::int64_t>(lo, 0); hi = std::min<std::int64_t>(hi, 0); }
                    return true;
                }
                if (node->kind == ExprKind::Binary) {
                    if (node->op == "&&" && !negate) {
                        return applyAtom(node->lhs, varKey, width, isSigned, false) &&
                               applyAtom(node->rhs, varKey, width, isSigned, false);
                    }
                    if (node->op == "||" && negate) {
                        return applyAtom(node->lhs, varKey, width, isSigned, true) &&
                               applyAtom(node->rhs, varKey, width, isSigned, true);
                    }
                    std::string op = node->op;
                    auto L = node->lhs;
                    auto R = node->rhs;
                    if (negate) {
                        if (op == "==") op = "!=";
                        else if (op == "!=") op = "==";
                        else if (op == "<") op = ">=";
                        else if (op == "<=") op = ">";
                        else if (op == ">") op = "<=";
                        else if (op == ">=") op = "<";
                        else return false;
                    }
                    if (L && L->kind == ExprKind::Const && R && R->kind != ExprKind::Const) {
                        std::swap(L, R);
                        if (op == "<") op = ">";
                        else if (op == "<=") op = ">=";
                        else if (op == ">") op = "<";
                        else if (op == ">=") op = "<=";
                    }
                    if (!L || !R || R->kind != ExprKind::Const) return false;
                    const std::uint64_t mask = widthMask(width);
                    const int opW = std::max(selfWidth(L), selfWidth(R));
                    const bool opSigned = exprIsSigned(L) && exprIsSigned(R);
                    const std::uint64_t cExt = R->isFillAllOnes
                        ? widthMask(opW)
                        : extendToWidth(R->constVal, R->width > 0 ? R->width : 32, opSigned && R->isSigned, opW);

                    // `~var != C` (note `~var == C` handled above)
                    if (L->kind == ExprKind::Unary && L->op == "~" && L->lhs &&
                        L->lhs->kind == ExprKind::Var && L->lhs->varKey == varKey && (op == "==" || op == "!=")) {
                        const std::uint64_t opMask = widthMask(opW);
                        const std::uint64_t invOp = (~cExt) & opMask;
                        bool feasible = true;
                        if (opW > width) {
                            const std::uint64_t recon = extendToWidth(invOp & mask, width, opSigned && isSigned, opW);
                            if ((recon & opMask) != invOp) feasible = false;
                        }
                        if (!feasible) {
                            if (op == "==") { lo = 1; hi = 0; }
                            return true;
                        }
                        const std::uint64_t inv = invOp & mask;
                        const std::int64_t iv = isSigned ? signExtend(inv, width) : static_cast<std::int64_t>(inv);
                        if (op == "==") { lo = std::max(lo, iv); hi = std::min(hi, iv); }
                        else excluded.insert(iv);
                        return true;
                    }
                    // `(var & M) == C`
                    if (L->kind == ExprKind::Binary && L->op == "&" && op == "==" &&
                        L->lhs && L->lhs->kind == ExprKind::Var && L->lhs->varKey == varKey &&
                        L->rhs && L->rhs->kind == ExprKind::Const) {
                        const std::uint64_t m = L->rhs->constVal & mask;
                        const std::uint64_t cMasked = cExt & mask;
                        if ((cExt & ~mask) != 0ULL) { lo = 1; hi = 0; return true; }
                        if ((cMasked & ~m) != 0ULL) { lo = 1; hi = 0; return true; }
                        if (((reqMask & m) & (reqVal ^ cMasked)) != 0ULL) { lo = 1; hi = 0; return true; }
                        reqMask |= m;
                        reqVal |= (cMasked & m);
                        return true;
                    }
                    // `(var >> K) == C` on unsigned variable -> bounded interval [C<<K .. ((C+1)<<K)-1]
                    if (L->kind == ExprKind::Binary && L->op == ">>" && op == "==" &&
                        L->lhs && L->lhs->kind == ExprKind::Var && L->lhs->varKey == varKey &&
                        L->rhs && L->rhs->kind == ExprKind::Const && !isSigned) {
                        const std::uint64_t sh = L->rhs->constVal;
                        if (sh < static_cast<std::uint64_t>(width) && sh < 63ULL) {
                            const std::uint64_t maxQ = (width >= 64) ? (~0ULL >> sh) : (widthMask(width) >> sh);
                            if (cExt > maxQ) { lo = 1; hi = 0; return true; }
                            const std::uint64_t rLo = cExt << sh;
                            const std::uint64_t rHi = std::min<std::uint64_t>(
                                widthMask(width),
                                rLo + ((std::uint64_t{1} << sh) - 1ULL));
                            if (rHi <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
                                lo = std::max(lo, static_cast<std::int64_t>(rLo));
                                hi = std::min(hi, static_cast<std::int64_t>(rHi));
                                return true;
                            }
                        }
                    }
                    // Direct `var op C` (or `$signed(var) op C` when var matches sign domain)
                    if (L->kind == ExprKind::Var && L->varKey == varKey && (opSigned == isSigned) && opW <= 63) {
                        const std::int64_t cVal = opSigned ? signExtend(cExt, opW) : static_cast<std::int64_t>(cExt);
                        if (op == "==") { lo = std::max(lo, cVal); hi = std::min(hi, cVal); }
                        else if (op == "!=") excluded.insert(cVal);
                        else if (op == "<") hi = std::min(hi, cVal - 1);
                        else if (op == "<=") hi = std::min(hi, cVal);
                        else if (op == ">") lo = std::max(lo, cVal + 1);
                        else if (op == ">=") lo = std::max(lo, cVal);
                        else return false;
                        return true;
                    }
                }
                return false;
            }

            std::optional<std::vector<std::uint64_t>> boundedCandidates(int width, bool isSigned) const {
                if (explicitCandidates) {
                    if (explicitCandidates->size() <= 4096) {
                        return std::vector<std::uint64_t>(explicitCandidates->begin(), explicitCandidates->end());
                    }
                    return std::nullopt;
                }
                if (lo > hi) return std::vector<std::uint64_t>{};
                const auto span = static_cast<std::uint64_t>(hi) - static_cast<std::uint64_t>(lo);
                if (span < 4096ULL) {
                    std::vector<std::uint64_t> out;
                    out.reserve(static_cast<std::size_t>(span + 1));
                    const std::uint64_t m = widthMask(width);
                    for (std::int64_t v = lo; v <= hi; ++v) {
                        if (excluded.contains(v)) continue;
                        const std::uint64_t raw = static_cast<std::uint64_t>(v) & m;
                        if (reqMask != 0 && ((raw & reqMask) != reqVal)) continue;
                        out.push_back(raw);
                        if (v == hi) break;
                    }
                    (void)isSigned;
                    return out;
                }
                return std::nullopt;
            }

            std::optional<bool> isSatisfiable(int width = 64, bool isSigned = false) const {
                if (!valid) return std::nullopt;
                if (explicitCandidates) {
                    for (const auto raw : *explicitCandidates) {
                        if (reqMask != 0 && ((raw & reqMask) != reqVal)) continue;
                        const std::int64_t v = isSigned ? signExtend(raw, width) : static_cast<std::int64_t>(raw);
                        if (v < lo || v > hi) continue;
                        if (excluded.contains(v)) continue;
                        return true;
                    }
                    return false;
                }
                if (lo > hi) return false;
                if (reqMask != 0) {
                    if (lo == hi) {
                        const auto u = static_cast<std::uint64_t>(lo);
                        if ((u & reqMask) != reqVal) return false;
                        return !excluded.contains(lo);
                    }
                    const auto lim = std::min<std::int64_t>(hi, lo + 4096);
                    for (std::int64_t x = lo; x <= lim; ++x) {
                        if ((static_cast<std::uint64_t>(x) & reqMask) == reqVal && !excluded.contains(x))
                            return true;
                    }
                    if (lim == hi) return false;
                    return std::nullopt;
                }
                if (lo == hi) return !excluded.contains(lo);
                const std::uint64_t span = static_cast<std::uint64_t>(hi) - static_cast<std::uint64_t>(lo);
                if (span >= excluded.size()) return true;
                for (std::int64_t x = lo; x <= hi; ++x) {
                    if (!excluded.contains(x)) return true;
                    if (x == hi) break;
                }
                return false;
            }
        };

        // Check satisfiable intersection between two guards (narrow & wide semantically consistent!).
        // Returns Disjoint (proven empty), Intersect (proven witness), or Unknown.
        static GuardRelation checkIntersection(const ConditionGuard& g1,
                                               const ConditionGuard& g2,
                                               bool allowIndependentEmptyCheck = true) {
            if (g1.contradictory || g2.contradictory) return GuardRelation::Disjoint;
            if (g1.hasUnknown || g2.hasUnknown) return GuardRelation::Unknown;

            std::map<std::string, SignalType> vars1, vars2;
            for (const auto& c : g1.clauses) collectExprVarInfo(c, vars1);
            for (const auto& c : g2.clauses) collectExprVarInfo(c, vars2);

            // If BOTH guards reference variables and share NO variable, treat as Unknown
            // (independent enable idiom, e.g. `if (en1) q<=a; if (en2) q<=b;`).
            if (allowIndependentEmptyCheck && !vars1.empty() && !vars2.empty()) {
                bool shared = false;
                for (const auto& [k, _] : vars1) {
                    if (vars2.contains(k)) { shared = true; break; }
                }
                if (!shared) return GuardRelation::Unknown;
            }

            std::vector<std::shared_ptr<ExprNode>> allClauses = g1.clauses;
            allClauses.insert(allClauses.end(), g2.clauses.begin(), g2.clauses.end());
            if (allClauses.empty()) return GuardRelation::Intersect;

            std::map<std::string, SignalType> allVars = vars1;
            for (const auto& [k, v] : vars2) allVars[k] = v;

            // Connected components over variables
            std::vector<std::string> varNames;
            std::map<std::string, std::size_t> varIdx;
            for (const auto& [k, _] : allVars) {
                varIdx[k] = varNames.size();
                varNames.push_back(k);
            }
            std::vector<std::size_t> parent(varNames.size());
            for (std::size_t i = 0; i < parent.size(); ++i) parent[i] = i;
            auto findRoot = [&](std::size_t x) {
                while (parent[x] != x) { parent[x] = parent[parent[x]]; x = parent[x]; }
                return x;
            };
            auto unite = [&](std::size_t a, std::size_t b) {
                a = findRoot(a); b = findRoot(b);
                if (a != b) parent[a] = b;
            };

            std::vector<std::set<std::string>> clauseVars(allClauses.size());
            for (std::size_t ci = 0; ci < allClauses.size(); ++ci) {
                collectExprVars(allClauses[ci], clauseVars[ci]);
                if (clauseVars[ci].size() >= 2) {
                    const auto first = varIdx[*clauseVars[ci].begin()];
                    for (const auto& vn : clauseVars[ci]) unite(first, varIdx[vn]);
                }
            }

            std::map<std::size_t, std::vector<std::size_t>> compClauses;
            std::map<std::size_t, std::vector<std::string>> compVars;
            for (std::size_t vi = 0; vi < varNames.size(); ++vi) {
                compVars[findRoot(vi)].push_back(varNames[vi]);
            }
            bool anyUnknown = false;
            for (std::size_t ci = 0; ci < allClauses.size(); ++ci) {
                if (clauseVars[ci].empty()) {
                    std::map<std::string, std::uint64_t> emptyEnv;
                    const auto ev = evalAst(allClauses[ci], emptyEnv);
                    if (!ev.valid) { anyUnknown = true; continue; }
                    if (ev.val == 0) return GuardRelation::Disjoint;
                    continue;
                }
                const auto root = findRoot(varIdx[*clauseVars[ci].begin()]);
                compClauses[root].push_back(ci);
            }

            for (const auto& [root, cIdxs] : compClauses) {
                const auto& cvars = compVars[root];

                // Step A: Build sound finite candidate set per variable in component!
                // Supports:
                //   1. Bounded intervals / exact equality candidates (`x == C`, `~x == C`, `(x >> K) == C`, `lo..hi`)
                //   2. Exact bit-usage projection when a wide variable is ONLY accessed via static bit-slices
                //      or low-bit AssignCast truncations (<= 12 distinct accessed bit positions)
                //   3. Full finite domain for narrow variables (`width <= 12`).
                auto collectUsedBitsForVar = [&](const std::string& targetVar,
                                                 const SignalType& varType,
                                                 std::set<int>& usedBits,
                                                 bool& usedUnsliced) {
                    auto walk = [&](auto&& self, const std::shared_ptr<ExprNode>& node) -> void {
                        if (!node || usedUnsliced) return;
                        if (node->kind == ExprKind::Slice && !node->sliceDynamic &&
                            node->lhs && node->lhs->kind == ExprKind::Var && node->lhs->varKey == targetVar) {
                            for (int b = node->sliceLo; b <= node->sliceHi; ++b) {
                                if (b >= 0 && b < 64) usedBits.insert(b);
                            }
                            return;
                        }
                        if (node->kind == ExprKind::AssignCast &&
                            node->lhs && node->lhs->kind == ExprKind::Var && node->lhs->varKey == targetVar &&
                            node->width > 0 && node->width <= 12) {
                            for (int b = 0; b < node->width; ++b) usedBits.insert(b);
                            return;
                        }
                        if (node->kind == ExprKind::Binary && node->op == "&" && node->lhs && node->rhs) {
                            std::shared_ptr<ExprNode> varSide, constSide;
                            if (node->lhs->kind == ExprKind::Var && node->lhs->varKey == targetVar &&
                                node->rhs->kind == ExprKind::Const && !node->rhs->isFillAllOnes) {
                                varSide = node->lhs; constSide = node->rhs;
                            } else if (node->rhs->kind == ExprKind::Var && node->rhs->varKey == targetVar &&
                                       node->lhs->kind == ExprKind::Const && !node->lhs->isFillAllOnes) {
                                varSide = node->rhs; constSide = node->lhs;
                            }
                            if (varSide && constSide) {
                                const int cw = constSide->width > 0 ? constSide->width : 32;
                                const int opW = std::max(varType.width, cw);
                                const bool opSigned = varType.isSigned && constSide->isSigned;
                                const std::uint64_t m = extendToWidth(constSide->constVal, cw, opSigned, opW);
                                for (int b = 0; b < opW && b < 64; ++b) {
                                    if ((m >> b) & 1ULL) {
                                        if (b < varType.width) usedBits.insert(b);
                                        else if (opSigned && varType.width > 0) usedBits.insert(varType.width - 1);
                                    }
                                }
                                return;
                            }
                        }
                        if (node->kind == ExprKind::Var && node->varKey == targetVar) {
                            usedUnsliced = true;
                            return;
                        }
                        self(self, node->cond);
                        self(self, node->lhs);
                        self(self, node->rhs);
                        for (const auto& ch : node->children) self(self, ch);
                    };
                    for (std::size_t ci : cIdxs) walk(walk, allClauses[ci]);
                };

                std::vector<std::vector<std::uint64_t>> candSets;
                candSets.reserve(cvars.size());
                std::map<std::string, WideDomain> wideDoms;
                bool allFinite = true;
                std::uint64_t prodSize = 1;

                for (const auto& vn : cvars) {
                    const auto& st = allVars[vn];
                    WideDomain dom;
                    if (st.isSigned) {
                        dom.lo = (st.width >= 64) ? std::numeric_limits<std::int64_t>::min()
                                                  : -(std::int64_t{1} << (st.width - 1));
                        dom.hi = (st.width >= 64) ? std::numeric_limits<std::int64_t>::max()
                                                  : (std::int64_t{1} << (st.width - 1)) - 1;
                    } else {
                        dom.lo = 0;
                        dom.hi = (st.width >= 63) ? std::numeric_limits<std::int64_t>::max()
                                                  : static_cast<std::int64_t>(widthMask(st.width));
                    }
                    for (std::size_t ci : cIdxs) {
                        // Best-effort sound tightening from every clause mentioning `vn`
                        dom.applyAtom(allClauses[ci], vn, st.width, st.isSigned, false);
                    }
                    wideDoms[vn] = dom;

                    if (auto bounded = dom.boundedCandidates(st.width, st.isSigned)) {
                        if (bounded->empty()) return GuardRelation::Disjoint;
                        if (prodSize > 4096ULL / std::max<std::uint64_t>(1ULL, bounded->size())) {
                            allFinite = false;
                        } else {
                            prodSize *= bounded->size();
                            candSets.push_back(std::move(*bounded));
                        }
                    } else if (st.width <= 12) {
                        const std::uint64_t fullSpan = std::uint64_t{1} << st.width;
                        if (prodSize > 4096ULL / fullSpan) {
                            allFinite = false;
                        } else {
                            prodSize *= fullSpan;
                            std::vector<std::uint64_t> full;
                            full.reserve(static_cast<std::size_t>(fullSpan));
                            for (std::uint64_t v = 0; v < fullSpan; ++v) full.push_back(v);
                            candSets.push_back(std::move(full));
                        }
                    } else {
                        std::set<int> usedBits;
                        bool usedUnsliced = false;
                        collectUsedBitsForVar(vn, st, usedBits, usedUnsliced);
                        if (!usedUnsliced && !usedBits.empty() && usedBits.size() <= 12) {
                            const std::uint64_t projSpan = std::uint64_t{1} << usedBits.size();
                            if (prodSize > 4096ULL / projSpan) {
                                allFinite = false;
                            } else {
                                prodSize *= projSpan;
                                std::vector<int> bitList(usedBits.begin(), usedBits.end());
                                std::vector<std::uint64_t> projVals;
                                projVals.reserve(static_cast<std::size_t>(projSpan));
                                for (std::uint64_t maskIdx = 0; maskIdx < projSpan; ++maskIdx) {
                                    std::uint64_t raw = 0ULL;
                                    for (std::size_t bi = 0; bi < bitList.size(); ++bi) {
                                        if ((maskIdx >> bi) & 1ULL) raw |= (std::uint64_t{1} << bitList[bi]);
                                    }
                                    projVals.push_back(raw);
                                }
                                candSets.push_back(std::move(projVals));
                            }
                        } else {
                            allFinite = false;
                        }
                    }
                }

                // Step B: Exact bit-vector evaluation over the sound candidate product (<= 4096)!
                if (allFinite && candSets.size() == cvars.size() && prodSize > 0 && prodSize <= 4096ULL) {
                    std::map<std::string, std::uint64_t> env;
                    bool foundWitness = false;
                    bool anyInvalidEval = false;
                    for (std::uint64_t code = 0; code < prodSize; ++code) {
                        std::uint64_t rem = code;
                        for (std::size_t vi = 0; vi < cvars.size(); ++vi) {
                            const auto sz = static_cast<std::uint64_t>(candSets[vi].size());
                            env[cvars[vi]] = candSets[vi][static_cast<std::size_t>(rem % sz)];
                            rem /= sz;
                        }
                        bool allTrue = true;
                        bool rowInvalid = false;
                        for (std::size_t ci : cIdxs) {
                            const auto ev = evalAst(allClauses[ci], env);
                            if (!ev.valid) { rowInvalid = true; allTrue = false; break; }
                            if (ev.val == 0) { allTrue = false; break; }
                        }
                        if (rowInvalid) anyInvalidEval = true;
                        if (allTrue) { foundWitness = true; break; }
                    }
                    if (!foundWitness) {
                        if (!anyInvalidEval) return GuardRelation::Disjoint;
                        anyUnknown = true;
                    }
                } else if (cvars.size() == 1) {
                    // Step C: Wide single variable symbolic fallback when domain > 4096
                    const auto& vn = cvars.front();
                    const auto& st = allVars[vn];
                    WideDomain dom;
                    if (st.isSigned) {
                        dom.lo = (st.width >= 64) ? std::numeric_limits<std::int64_t>::min()
                                                  : -(std::int64_t{1} << (st.width - 1));
                        dom.hi = (st.width >= 64) ? std::numeric_limits<std::int64_t>::max()
                                                  : (std::int64_t{1} << (st.width - 1)) - 1;
                    } else {
                        dom.lo = 0;
                        dom.hi = (st.width >= 63) ? std::numeric_limits<std::int64_t>::max()
                                                  : static_cast<std::int64_t>(widthMask(st.width));
                    }
                    bool allHandled = true;
                    for (std::size_t ci : cIdxs) {
                        if (!dom.applyAtom(allClauses[ci], vn, st.width, st.isSigned, false)) {
                            allHandled = false;
                            break;
                        }
                    }
                    if (!allHandled) {
                        anyUnknown = true;
                    } else {
                        const auto sat = dom.isSatisfiable(st.width, st.isSigned);
                        if (!sat) anyUnknown = true;
                        else if (!*sat) return GuardRelation::Disjoint;
                    }
                    // Sound existential witness search for wide single variable:
                    // only promotes Unknown -> Intersect if a real concrete bit-pattern satisfies ALL clauses!
                    if (anyUnknown) {
                        std::set<std::uint64_t> probeVals;
                        const std::uint64_t m = widthMask(st.width);
                        for (std::uint64_t v = 0; v < 256ULL; ++v) probeVals.insert(v & m);
                        for (std::uint64_t k = 0; k < 64ULL; ++k) probeVals.insert((m - k) & m);
                        if (st.width > 1 && st.width <= 64) {
                            const std::uint64_t half = std::uint64_t{1} << (st.width - 1);
                            for (std::uint64_t k = 0; k < 16ULL; ++k) {
                                probeVals.insert((half + k) & m);
                                probeVals.insert((half - k) & m);
                            }
                        }
                        auto collectConsts = [&](auto&& self, const std::shared_ptr<ExprNode>& node) -> void {
                            if (!node) return;
                            if (node->kind == ExprKind::Const && !node->isFillAllOnes) {
                                const std::uint64_t cv = node->constVal;
                                probeVals.insert(cv & m);
                                probeVals.insert((cv + 1ULL) & m);
                                probeVals.insert((cv - 1ULL) & m);
                                probeVals.insert((~cv) & m);
                                probeVals.insert((0ULL - cv) & m);
                            }
                            self(self, node->cond);
                            self(self, node->lhs);
                            self(self, node->rhs);
                            for (const auto& ch : node->children) self(self, ch);
                        };
                        for (std::size_t ci : cIdxs) collectConsts(collectConsts, allClauses[ci]);
                        std::map<std::string, std::uint64_t> env;
                        bool foundConcrete = false;
                        for (const auto pv : probeVals) {
                            env[vn] = pv;
                            bool allTrue = true;
                            for (std::size_t ci : cIdxs) {
                                const auto ev = evalAst(allClauses[ci], env);
                                if (!ev.valid || ev.val == 0) { allTrue = false; break; }
                            }
                            if (allTrue) { foundConcrete = true; break; }
                        }
                        if (foundConcrete) anyUnknown = false;
                    }
                } else {
                    // Sound existential witness search for 2 wide variables (never claims Disjoint!)
                    bool foundConcrete = false;
                    if (cvars.size() == 2) {
                        std::vector<std::vector<std::uint64_t>> pv(2);
                        for (std::size_t vi = 0; vi < 2; ++vi) {
                            const std::uint64_t m = widthMask(allVars[cvars[vi]].width);
                            std::set<std::uint64_t> s;
                            for (std::uint64_t v = 0; v < 16ULL; ++v) s.insert(v & m);
                            s.insert(m);
                            s.insert((m - 1ULL) & m);
                            pv[vi].assign(s.begin(), s.end());
                        }
                        std::map<std::string, std::uint64_t> env;
                        for (const auto v0 : pv[0]) {
                            env[cvars[0]] = v0;
                            for (const auto v1 : pv[1]) {
                                env[cvars[1]] = v1;
                                bool allTrue = true;
                                for (std::size_t ci : cIdxs) {
                                    const auto ev = evalAst(allClauses[ci], env);
                                    if (!ev.valid || ev.val == 0) { allTrue = false; break; }
                                }
                                if (allTrue) { foundConcrete = true; break; }
                            }
                            if (foundConcrete) break;
                        }
                    }
                    if (!foundConcrete) anyUnknown = true;
                }
            }
            return anyUnknown ? GuardRelation::Unknown : GuardRelation::Intersect;
        }
    };

    struct IndexedWrite {
        std::string symbolicExpr;
        std::set<std::string> deps;
        std::shared_ptr<ExprNode> loExpr; // non-null if index lower bound parsed as ExprNode
        std::shared_ptr<ExprNode> hiExpr; // non-null if index upper bound parsed as ExprNode
    };

    struct WriteSet {
        bool whole{false};
        std::vector<BitInterval> intervals;
        std::map<std::string, IndexedWrite> indexed;

        bool overlapsWhole() const { return whole || !intervals.empty() || !indexed.empty(); }

        bool overlapsInterval(std::int64_t lo, std::int64_t hi) const {
            if (whole) return true;
            for (const auto& iv : intervals) {
                if (std::max(iv.lo, lo) <= std::min(iv.hi, hi)) return true;
            }
            return false;
        }

        void addWhole() {
            whole = true;
            intervals.clear();
            indexed.clear();
        }

        void addInterval(std::int64_t lo, std::int64_t hi) {
            if (whole) return;
            if (lo > hi) std::swap(lo, hi);
            intervals.push_back({lo, hi});
            normalize();
        }

        void addIndexed(const IndexedWrite& iw) {
            if (whole) return;
            if (!iw.symbolicExpr.empty()) indexed[iw.symbolicExpr] = iw;
        }

        void invalidateDeps(const std::set<std::string>& modified) {
            if (indexed.empty() || modified.empty()) return;
            for (auto it = indexed.begin(); it != indexed.end();) {
                bool stale = false;
                for (const auto& d : it->second.deps) {
                    if (modified.contains(d)) { stale = true; break; }
                }
                // Only invalidate entries that do NOT carry versioned loExpr/hiExpr!
                if (stale && !it->second.loExpr) it = indexed.erase(it);
                else ++it;
            }
        }

        void normalize() {
            if (intervals.size() <= 1) return;
            std::sort(intervals.begin(), intervals.end(), [](const BitInterval& a, const BitInterval& b) {
                return a.lo != b.lo ? a.lo < b.lo : a.hi < b.hi;
            });
            std::vector<BitInterval> merged;
            merged.reserve(intervals.size());
            for (const auto& iv : intervals) {
                if (merged.empty() || iv.lo > merged.back().hi + 1) {
                    merged.push_back(iv);
                } else if (iv.hi > merged.back().hi) {
                    merged.back().hi = iv.hi;
                }
            }
            intervals = std::move(merged);
        }

        bool empty() const { return !whole && intervals.empty() && indexed.empty(); }
    };

    using WriteMap = std::map<std::string, WriteSet>;

    struct GuardedWrite {
        ConditionGuard guard;
        WriteMap writes;
    };

    struct BranchStep {
        std::optional<ConditionGuard> negatedCond;
        bool provablyTautology{false};
        bool opaque{false};
        std::string canonicalText;
    };

    struct EnclosingDefault {
        ConditionGuard guard;
        std::size_t branchDepth{0};
        WriteMap writes;
    };

    struct PathState {
        WriteMap definite;
        std::vector<GuardedWrite> guarded;
        std::vector<EnclosingDefault> enclosingDefaults;
        // SSA blocking write-version counter & deterministic RHS bindings per signal.
        // Non-blocking `<=` updates take effect in NBA region and do NOT advance
        // active-region blocking versions within the same process activation.
        std::map<std::string, std::size_t> blockingVersion;
        std::map<std::string, std::shared_ptr<ExprNode>> blockingBindings;

        std::string currentVersionKey(const std::string& sig) const {
            const auto it = blockingVersion.find(sig);
            const std::size_t v = (it != blockingVersion.end()) ? it->second : 0;
            return sig + "@" + std::to_string(v);
        }

        void recordBlockingAssignment(const std::string& sig,
                                      const std::shared_ptr<ExprNode>& rhsCast) {
            const std::size_t newVer = ++blockingVersion[sig];
            const std::string newKey = sig + "@" + std::to_string(newVer);
            if (rhsCast && !exprContainsUnknown(rhsCast)) {
                blockingBindings[newKey] = rhsCast;
            } else {
                blockingBindings.erase(newKey);
            }
            const std::set<std::string> mod{sig};
            for (auto& [_, ws] : definite) ws.invalidateDeps(mod);
            for (auto& gw : guarded) {
                for (auto& [_, ws] : gw.writes) ws.invalidateDeps(mod);
            }
            for (auto& ed : enclosingDefaults) {
                for (auto& [_, ws] : ed.writes) ws.invalidateDeps(mod);
            }
        }

        void invalidateBlockingOpaque(const std::set<std::string>& newlyModified) {
            if (newlyModified.empty()) return;
            for (const auto& s : newlyModified) {
                const std::size_t newVer = ++blockingVersion[s];
                blockingBindings.erase(s + "@" + std::to_string(newVer));
            }
            for (auto& [_, ws] : definite) ws.invalidateDeps(newlyModified);
            for (auto& gw : guarded) {
                for (auto& [_, ws] : gw.writes) ws.invalidateDeps(newlyModified);
            }
            for (auto& ed : enclosingDefaults) {
                for (auto& [_, ws] : ed.writes) ws.invalidateDeps(newlyModified);
            }
        }

        static std::set<std::string> diffBlockingVersions(
            const std::map<std::string, std::size_t>& before,
            const std::map<std::string, std::size_t>& after) {
            std::set<std::string> changed;
            for (const auto& [s, ver] : after) {
                const auto it = before.find(s);
                if (it == before.end() || ver > it->second) changed.insert(s);
            }
            return changed;
        }
    };

    struct LValueTarget {
        std::string signal;
        bool whole{false};
        bool dynamic{false};
        std::int64_t lo{0};
        std::int64_t hi{0};
        std::string symbolicExpr;
        std::set<std::string> symbolicDeps;
        std::shared_ptr<ExprNode> loExpr;
        std::shared_ptr<ExprNode> hiExpr;
    };

    const std::vector<parser::HdlToken>& tokens_;
    const VerilogProjectParamEnvs* projectEnvs_{nullptr};
    std::vector<std::size_t> found_;
    const ModuleScope* currentModuleScope_{nullptr};

    static std::shared_ptr<ExprNode> makeConstNode(std::int64_t v, int w = 32, bool sg = true) {
        auto n = std::make_shared<ExprNode>();
        n->kind = ExprKind::Const;
        n->constVal = static_cast<std::uint64_t>(v) & widthMask(w);
        n->width = w;
        n->isSigned = sg;
        n->sized = true;
        return n;
    }

    static std::shared_ptr<ExprNode> makeBinaryNode(const std::string& op,
                                                    const std::shared_ptr<ExprNode>& l,
                                                    const std::shared_ptr<ExprNode>& r) {
        auto n = std::make_shared<ExprNode>();
        n->kind = ExprKind::Binary;
        n->op = op;
        n->lhs = l;
        n->rhs = r;
        n->width = (op == "&&" || op == "||" || isCompareOp(op)) ? 1 : std::max(selfWidth(l), selfWidth(r));
        n->sized = true;
        return n;
    }

    static WriteSet intersectWriteSets(const WriteSet& a, const WriteSet& b) {
        WriteSet out;
        if (a.whole && b.whole) { out.whole = true; return out; }
        if (a.whole) return b;
        if (b.whole) return a;
        for (const auto& ia : a.intervals) {
            for (const auto& ib : b.intervals) {
                const auto lo = std::max(ia.lo, ib.lo);
                const auto hi = std::min(ia.hi, ib.hi);
                if (lo <= hi) out.intervals.push_back({lo, hi});
            }
        }
        out.normalize();
        for (const auto& [expr, iw] : a.indexed) {
            if (b.indexed.contains(expr)) out.indexed.emplace(expr, iw);
        }
        return out;
    }

    static WriteMap extractWholeWrites(WriteMap& wm) {
        WriteMap wholes;
        for (auto it = wm.begin(); it != wm.end(); ) {
            if (it->second.whole) {
                wholes.emplace(it->first, std::move(it->second));
                it = wm.erase(it);
            } else {
                ++it;
            }
        }
        return wholes;
    }

    static void clearWholeWrites(WriteMap& wm) {
        for (auto it = wm.begin(); it != wm.end(); ) {
            if (it->second.whole) it = wm.erase(it);
            else ++it;
        }
    }

    std::string canonicalConditionText(std::size_t begin, std::size_t end) const {
        std::string out;
        for (std::size_t k = begin; k < end && k < tokens_.size(); ++k) {
            if (!out.empty()) out.push_back(' ');
            out += tokens_[k].text;
        }
        return out;
    }

    static bool isStrictlyOptionalOverride(const EnclosingDefault& enc,
                                           const std::vector<BranchStep>& branchSteps) {
        if (enc.branchDepth >= branchSteps.size()) return false;
        // An enclosing default write remains live on at least one untaken path iff at least one
        // branch step entered after `enc` is NOT provably tautological under `enc.guard`.
        for (std::size_t k = enc.branchDepth; k < branchSteps.size(); ++k) {
            const auto& step = branchSteps[k];
            if (step.provablyTautology) continue;
            if (step.negatedCond) {
                if (ConditionGuard::checkIntersection(enc.guard, *step.negatedCond, false) ==
                    GuardRelation::Disjoint) {
                    continue; // `enc.guard => cond_k`, so this step cannot be false
                }
                return true; // `enc.guard && !cond_k` is satisfiable (or unknown): genuinely optional
            }
            if (step.opaque) return true;
        }
        return false; // Every intermediate branch step is implied/tautological -> same-condition override!
    }

    static WriteMap unionWriteMaps(const WriteMap& a, const WriteMap& b) {
        WriteMap out = a;
        for (const auto& [name, wb] : b) {
            auto& dst = out[name];
            if (wb.whole) {
                dst.addWhole();
            } else {
                for (const auto& iv : wb.intervals) dst.addInterval(iv.lo, iv.hi);
                for (const auto& [expr, iw] : wb.indexed) dst.addIndexed(iw);
            }
        }
        return out;
    }

    static WriteMap intersectWriteMaps(const WriteMap& a, const WriteMap& b) {
        WriteMap out;
        for (const auto& [name, wa] : a) {
            const auto it = b.find(name);
            if (it == b.end()) continue;
            auto common = intersectWriteSets(wa, it->second);
            if (!common.empty()) out.emplace(name, std::move(common));
        }
        return out;
    }

    // Exact interval subtraction: removes `wb` intervals from `wa` without dropping partial remnants!
    static WriteMap subtractWriteMaps(const WriteMap& after, const WriteMap& before) {
        WriteMap delta;
        for (const auto& [name, wa] : after) {
            const auto it = before.find(name);
            if (it == before.end()) {
                if (!wa.empty()) delta.emplace(name, wa);
                continue;
            }
            const auto& wb = it->second;
            if (wb.whole) continue;
            WriteSet diff;
            if (wa.whole) {
                diff.whole = true;
            } else {
                for (const auto& iv : wa.intervals) {
                    std::vector<BitInterval> pieces{iv};
                    for (const auto& sub : wb.intervals) {
                        std::vector<BitInterval> next;
                        for (const auto& p : pieces) {
                            if (sub.hi < p.lo || sub.lo > p.hi) {
                                next.push_back(p);
                            } else {
                                if (p.lo < sub.lo) next.push_back({p.lo, sub.lo - 1});
                                if (sub.hi < p.hi) next.push_back({sub.hi + 1, p.hi});
                            }
                        }
                        pieces = std::move(next);
                        if (pieces.empty()) break;
                    }
                    for (const auto& p : pieces) diff.addInterval(p.lo, p.hi);
                }
                for (const auto& [expr, iw] : wa.indexed) {
                    if (!wb.indexed.contains(expr)) diff.indexed.emplace(expr, iw);
                }
            }
            if (!diff.empty()) delta.emplace(name, std::move(diff));
        }
        return delta;
    }

    [[nodiscard]] std::size_t afterBalanced(std::size_t open, std::string_view left,
                                            std::string_view right) const {
        if (open >= tokens_.size() || tokens_[open].text != left) return tokens_.size();
        int depth = 0;
        for (auto i = open; i < tokens_.size(); ++i) {
            if (tokens_[i].text == left) ++depth;
            else if (tokens_[i].text == right && --depth == 0) return i + 1;
        }
        return tokens_.size();
    }

    [[nodiscard]] std::size_t skipAttributes(std::size_t pos) const {
        while (pos + 1 < tokens_.size() &&
               tokens_[pos].text == "(" && tokens_[pos + 1].text == "*") {
            std::size_t k = pos + 2;
            while (k + 1 < tokens_.size() &&
                   !(tokens_[k].text == "*" && tokens_[k + 1].text == ")")) {
                ++k;
            }
            if (k + 1 >= tokens_.size()) return tokens_.size();
            pos = k + 2;
        }
        return pos;
    }

    struct ParsedLiteral {
        std::uint64_t value{0};
        int width{0};     // 0 = unsized decimal
        bool isSigned{false};
        bool sized{false};
        bool isFillAllOnes{false};
    };

    static std::optional<ParsedLiteral> parseNumberLiteralFull(const std::string& raw) {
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
                    return ParsedLiteral{static_cast<std::uint64_t>(v), 0, true, false, false};
                }
            } catch (...) {}
            return std::nullopt;
        }
        int width = 32;
        bool sized = false;
        if (tick > 0) {
            try {
                std::size_t idx = 0;
                const auto w = std::stoll(s.substr(0, tick), &idx, 10);
                if (idx != tick || w <= 0 || w > 64) return std::nullopt;
                width = static_cast<int>(w);
                sized = true;
            } catch (...) { return std::nullopt; }
        }
        std::size_t p = tick + 1;
        if (p >= s.size()) return std::nullopt;
        if (tick == 0 && s.size() == 2) {
            if (s[1] == '0') return ParsedLiteral{0ULL, 1, false, false, false};
            if (s[1] == '1') return ParsedLiteral{~0ULL, 1, false, false, true};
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
            if (c == 'x' || c == 'z' || c == '?') return std::nullopt;
        }
        try {
            std::size_t idx = 0;
            const auto v = std::stoull(digits, &idx, base);
            if (idx == digits.size()) {
                return ParsedLiteral{sized ? (v & widthMask(width)) : v, sized ? width : 32, isSigned, sized, false};
            }
        } catch (...) {}
        return std::nullopt;
    }

    static std::optional<std::int64_t> parseNumberLiteral(const std::string& raw) {
        const auto lit = parseNumberLiteralFull(raw);
        if (!lit || lit->isFillAllOnes) return std::nullopt;
        return static_cast<std::int64_t>(lit->value);
    }

    std::optional<std::int64_t> evalConstExpr(std::size_t begin, std::size_t end,
                                              const std::map<std::string, std::int64_t>* params) const {
        return param_detail::evalVerilogConstTokens(tokens_, begin, end, params);
    }

    std::string canonicalTokens(std::size_t begin, std::size_t end,
                                std::set<std::string>& outSignals,
                                const PathState* state = nullptr) const {
        while (begin < end && tokens_[begin].text == "(" &&
               afterBalanced(begin, "(", ")") == end) {
            ++begin;
            --end;
        }
        const auto* params = currentModuleScope_ ? &currentModuleScope_->params : nullptr;
        std::string s;
        for (std::size_t i = begin; i < end; ++i) {
            if (!s.empty()) s.push_back(' ');
            if (tokens_[i].kind == parser::HdlTokenKind::Identifier) {
                if (!params || !params->contains(tokens_[i].text)) {
                    outSignals.insert(tokens_[i].text);
                    s += state ? state->currentVersionKey(tokens_[i].text) : tokens_[i].text;
                    continue;
                }
            }
            s += tokens_[i].text;
        }
        return s;
    }

    static bool isUnaryPrecedingToken(const std::string& prev) {
        return prev == "(" || prev == "[" || prev == "{" || prev == "," ||
               prev == "?" || prev == ":" || prev == "!" || prev == "~" ||
               prev == "+" || prev == "-" || prev == "*" || prev == "/" || prev == "%" ||
               prev == "<<" || prev == ">>" || prev == "<<<" || prev == ">>>" ||
               prev == "&" || prev == "|" || prev == "^" || prev == "~&" || prev == "~|" ||
               prev == "~^" || prev == "^~" || prev == "==" || prev == "!=" ||
               prev == "<" || prev == "<=" || prev == ">" || prev == ">=" ||
               prev == "&&" || prev == "||";
    }

    // Parse a bit/part-select `[ ... ]` applied to an already-parsed base expression `baseExpr`.
    std::shared_ptr<ExprNode> parsePostfixSlice(const std::shared_ptr<ExprNode>& baseExpr,
                                                std::size_t bracketBegin,
                                                std::size_t bracketEnd,
                                                const PathState* state,
                                                std::set<std::string>& expandingWires,
                                                const SignalType* baseSigType) const {
        auto makeUnknown = []() { return std::make_shared<ExprNode>(); };
        if (!baseExpr || baseExpr->kind == ExprKind::Unknown) return makeUnknown();
        if (bracketBegin + 2 >= bracketEnd || tokens_[bracketBegin].text != "[") return makeUnknown();
        const std::size_t inA = bracketBegin + 1;
        const std::size_t inB = bracketEnd - 1;
        const auto* params = currentModuleScope_ ? &currentModuleScope_->params : nullptr;

        const int baseW = selfWidth(baseExpr);
        const int baseLsb = baseSigType ? baseSigType->lsb : 0;
        const bool descending = baseSigType ? baseSigType->descending : true;

        int nest = 0;
        std::optional<std::size_t> colonPos;
        std::string partOp;
        for (std::size_t k = inA; k < inB; ++k) {
            const auto& t = tokens_[k].text;
            if (t == "(" || t == "[" || t == "{") { ++nest; continue; }
            if (t == ")" || t == "]" || t == "}") { --nest; continue; }
            if (nest != 0) continue;
            if (t == "+:" || t == "-:") { colonPos = k; partOp = t; break; }
            if (t == ":") {
                if (k > inA && (tokens_[k - 1].text == "+" || tokens_[k - 1].text == "-")) {
                    colonPos = k;
                    partOp = (tokens_[k - 1].text == "+") ? "+:" : "-:";
                    break;
                }
                colonPos = k; partOp = ":"; break;
            }
        }

        if (colonPos) {
            if (partOp == "+:" || partOp == "-:") {
                const std::size_t baseEnd = (tokens_[*colonPos].text == ":" && *colonPos > inA) ? (*colonPos - 1) : *colonPos;
                const auto w = evalConstExpr(*colonPos + 1, inB, params);
                if (!w || *w <= 0 || *w > 64) return makeUnknown();
                if (const auto baseIdx = evalConstExpr(inA, baseEnd, params)) {
                    const std::int64_t logicalLo = (partOp == "+:") ? *baseIdx : (*baseIdx - *w + 1);
                    const std::int64_t logicalHi = logicalLo + *w - 1;
                    const int p0 = descending ? static_cast<int>(logicalLo - baseLsb) : static_cast<int>(baseLsb - logicalHi);
                    const int p1 = p0 + static_cast<int>(*w) - 1;
                    if (p0 < 0 || p1 >= 64) return makeUnknown();
                    auto n = std::make_shared<ExprNode>();
                    n->kind = ExprKind::Slice;
                    n->lhs = baseExpr;
                    n->sliceLo = p0;
                    n->sliceHi = p1;
                    n->width = static_cast<int>(*w);
                    n->isSigned = false;
                    n->sized = true;
                    return n;
                }
                auto dynBase = parseExprAst(inA, baseEnd, state, expandingWires);
                if (!dynBase || dynBase->kind == ExprKind::Unknown) return makeUnknown();
                auto n = std::make_shared<ExprNode>();
                n->kind = ExprKind::Slice;
                n->lhs = baseExpr;
                n->cond = std::move(dynBase);
                n->sliceDynamic = true;
                n->sliceUp = (partOp == "+:");
                n->sliceBaseLsb = baseLsb;
                n->sliceDescending = descending;
                n->width = static_cast<int>(*w);
                n->isSigned = false;
                n->sized = true;
                return n;
            }
            const auto lhs = evalConstExpr(inA, *colonPos, params);
            const auto rhs = evalConstExpr(*colonPos + 1, inB, params);
            if (!lhs || !rhs) return makeUnknown();
            const std::int64_t logicalLo = std::min(*lhs, *rhs);
            const std::int64_t logicalHi = std::max(*lhs, *rhs);
            const std::int64_t w = logicalHi - logicalLo + 1;
            if (w <= 0 || w > 64) return makeUnknown();
            const int p0 = descending ? static_cast<int>(logicalLo - baseLsb) : static_cast<int>(baseLsb - logicalHi);
            const int p1 = p0 + static_cast<int>(w) - 1;
            if (p0 < 0 || p1 >= 64) return makeUnknown();
            (void)baseW;
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprKind::Slice;
            n->lhs = baseExpr;
            n->sliceLo = p0;
            n->sliceHi = p1;
            n->width = static_cast<int>(w);
            n->isSigned = false;
            n->sized = true;
            return n;
        }

        // Single bit-select `[idx]`
        if (const auto bit = evalConstExpr(inA, inB, params)) {
            const int p = descending ? static_cast<int>(*bit - baseLsb) : static_cast<int>(baseLsb - *bit);
            if (p < 0 || p >= 64) return makeUnknown();
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprKind::Slice;
            n->lhs = baseExpr;
            n->sliceLo = p;
            n->sliceHi = p;
            n->width = 1;
            n->isSigned = false;
            n->sized = true;
            return n;
        }
        auto dynIdx = parseExprAst(inA, inB, state, expandingWires);
        if (!dynIdx || dynIdx->kind == ExprKind::Unknown) return makeUnknown();
        auto n = std::make_shared<ExprNode>();
        n->kind = ExprKind::Slice;
        n->lhs = baseExpr;
        n->cond = std::move(dynIdx);
        n->sliceDynamic = true;
        n->sliceUp = true;
        n->sliceBaseLsb = baseLsb;
        n->sliceDescending = descending;
        n->width = 1;
        n->isSigned = false;
        n->sized = true;
        return n;
    }

    // Recursive-descent AST parser for Verilog expressions (full IEEE 1800 precedence).
    std::shared_ptr<ExprNode> parseExprAst(std::size_t begin, std::size_t end,
                                           const PathState* state,
                                           std::set<std::string>& expandingWires) const {
        auto makeUnknown = []() { return std::make_shared<ExprNode>(); };
        while (begin < end && tokens_[begin].text == "(" && afterBalanced(begin, "(", ")") == end) {
            ++begin;
            --end;
        }
        if (begin >= end) return makeUnknown();

        auto findLowestBinary = [&](const std::vector<std::string_view>& ops)
            -> std::optional<std::pair<std::size_t, std::pair<std::size_t, std::string>>> {
            int d = 0;
            for (std::size_t i = end; i > begin; --i) {
                const std::size_t idx = i - 1;
                const auto& t = tokens_[idx].text;
                if (t == ")" || t == "]" || t == "}") { ++d; continue; }
                if (t == "(" || t == "[" || t == "{") { --d; continue; }
                if (d != 0) continue;
                for (auto op : ops) {
                    if (t == op) {
                        // Exclude unary +/- and unary reduction ops at start or after another operator
                        if (op == "+" || op == "-" || op == "&" || op == "|" || op == "^" || op == "~^" || op == "^~") {
                            if (idx == begin || isUnaryPrecedingToken(tokens_[idx - 1].text)) continue;
                        }
                        if (op == "&" && ((idx + 1 < end && tokens_[idx + 1].text == "&") ||
                                          (idx > begin && tokens_[idx - 1].text == "&"))) continue;
                        if (op == "|" && ((idx + 1 < end && tokens_[idx + 1].text == "|") ||
                                          (idx > begin && tokens_[idx - 1].text == "|"))) continue;
                        if ((op == "<" || op == ">") &&
                            ((idx + 1 < end && tokens_[idx + 1].text == t) ||
                             (idx > begin && tokens_[idx - 1].text == t))) continue;
                        return std::make_pair(idx, std::make_pair(idx + 1, std::string(op)));
                    }
                    // Fallback for unmerged 3-char shift operators `<<<` / `>>>`
                    if (op.size() == 3 && idx + 2 < end && t.size() == 1 &&
                        tokens_[idx + 1].text.size() == 1 && tokens_[idx + 2].text.size() == 1 &&
                        t[0] == op[0] && tokens_[idx + 1].text[0] == op[1] && tokens_[idx + 2].text[0] == op[2]) {
                        return std::make_pair(idx, std::make_pair(idx + 3, std::string(op)));
                    }
                    // Fallback for unmerged 2-char operators
                    if (op.size() == 2 && idx + 1 < end && t.size() == 1 &&
                        tokens_[idx + 1].text.size() == 1 &&
                        t[0] == op[0] && tokens_[idx + 1].text[0] == op[1]) {
                        if ((op == "<<" || op == ">>") &&
                            ((idx + 2 < end && tokens_[idx + 2].text == t) ||
                             (idx > begin && tokens_[idx - 1].text == t))) continue;
                        return std::make_pair(idx, std::make_pair(idx + 2, std::string(op)));
                    }
                }
            }
            return std::nullopt;
        };

        // 0. Ternary conditional `cond ? trueExpr : falseExpr` (lowest precedence, right-associative)
        {
            int d = 0;
            std::optional<std::size_t> qPos;
            std::optional<std::size_t> cPos;
            int qNest = 0;
            for (std::size_t k = begin; k < end; ++k) {
                const auto& t = tokens_[k].text;
                if (t == "(" || t == "[" || t == "{") { ++d; continue; }
                if (t == ")" || t == "]" || t == "}") { --d; continue; }
                if (d != 0) continue;
                if (t == "?") {
                    if (!qPos) qPos = k;
                    else ++qNest;
                } else if (t == ":" && qPos) {
                    if (qNest == 0) { cPos = k; break; }
                    --qNest;
                }
            }
            if (qPos && cPos && *qPos > begin && *cPos > *qPos + 1 && *cPos + 1 < end) {
                auto n = std::make_shared<ExprNode>();
                n->kind = ExprKind::Ternary;
                n->cond = parseExprAst(begin, *qPos, state, expandingWires);
                n->lhs = parseExprAst(*qPos + 1, *cPos, state, expandingWires);
                n->rhs = parseExprAst(*cPos + 1, end, state, expandingWires);
                n->width = std::max(selfWidth(n->lhs), selfWidth(n->rhs));
                n->isSigned = exprIsSigned(n->lhs) && exprIsSigned(n->rhs);
                n->sized = true;
                return n;
            }
        }

        // 1. Logical OR
        if (auto m = findLowestBinary({"||"})) {
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprKind::Binary; n->op = "||"; n->width = 1; n->sized = true;
            n->lhs = parseExprAst(begin, m->first, state, expandingWires);
            n->rhs = parseExprAst(m->second.first, end, state, expandingWires);
            return n;
        }
        // 2. Logical AND
        if (auto m = findLowestBinary({"&&"})) {
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprKind::Binary; n->op = "&&"; n->width = 1; n->sized = true;
            n->lhs = parseExprAst(begin, m->first, state, expandingWires);
            n->rhs = parseExprAst(m->second.first, end, state, expandingWires);
            return n;
        }
        // Reject 4-state equality `===` / `!==` / `==?` / `!=?` as Unknown
        {
            int d = 0;
            for (std::size_t k = begin; k < end; ++k) {
                const auto& t = tokens_[k].text;
                if (t == "(" || t == "[" || t == "{") { ++d; continue; }
                if (t == ")" || t == "]" || t == "}") { --d; continue; }
                if (d == 0 && (t == "===" || t == "!==" || t == "==?" || t == "!=?")) return makeUnknown();
            }
        }
        // 3. Bitwise OR
        if (auto m = findLowestBinary({"|"})) {
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprKind::Binary; n->op = "|";
            n->lhs = parseExprAst(begin, m->first, state, expandingWires);
            n->rhs = parseExprAst(m->second.first, end, state, expandingWires);
            return n;
        }
        // 4. Bitwise XOR/XNOR
        if (auto m = findLowestBinary({"^", "^~", "~^"})) {
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprKind::Binary; n->op = m->second.second;
            n->lhs = parseExprAst(begin, m->first, state, expandingWires);
            n->rhs = parseExprAst(m->second.first, end, state, expandingWires);
            return n;
        }
        // 5. Bitwise AND
        if (auto m = findLowestBinary({"&"})) {
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprKind::Binary; n->op = "&";
            n->lhs = parseExprAst(begin, m->first, state, expandingWires);
            n->rhs = parseExprAst(m->second.first, end, state, expandingWires);
            return n;
        }
        // 6. Equality
        if (auto m = findLowestBinary({"==", "!="})) {
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprKind::Binary; n->op = m->second.second; n->width = 1; n->sized = true;
            n->lhs = parseExprAst(begin, m->first, state, expandingWires);
            n->rhs = parseExprAst(m->second.first, end, state, expandingWires);
            return n;
        }
        // 7. Relational
        if (auto m = findLowestBinary({"<=", ">=", "<", ">"})) {
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprKind::Binary; n->op = m->second.second; n->width = 1; n->sized = true;
            n->lhs = parseExprAst(begin, m->first, state, expandingWires);
            n->rhs = parseExprAst(m->second.first, end, state, expandingWires);
            return n;
        }
        // 8. Shift (<<, >>, <<<, >>>)
        if (auto m = findLowestBinary({"<<<", ">>>", "<<", ">>"})) {
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprKind::Binary; n->op = m->second.second;
            n->lhs = parseExprAst(begin, m->first, state, expandingWires);
            n->rhs = parseExprAst(m->second.first, end, state, expandingWires);
            return n;
        }
        // 9. Additive (+, -)
        if (auto m = findLowestBinary({"+", "-"})) {
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprKind::Binary; n->op = m->second.second;
            n->lhs = parseExprAst(begin, m->first, state, expandingWires);
            n->rhs = parseExprAst(m->second.first, end, state, expandingWires);
            return n;
        }
        // 10. Multiplicative (*, /, %)
        if (auto m = findLowestBinary({"*", "/", "%"})) {
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprKind::Binary; n->op = m->second.second;
            n->lhs = parseExprAst(begin, m->first, state, expandingWires);
            n->rhs = parseExprAst(m->second.first, end, state, expandingWires);
            return n;
        }
        // 11. Unary (!, ~, +, -, and reductions |, &, ^, ~|, ~&, ~^, ^~)
        const auto& firstTok = tokens_[begin].text;
        if (begin + 2 < end &&
            ((firstTok == "~" && (tokens_[begin + 1].text == "|" || tokens_[begin + 1].text == "&" || tokens_[begin + 1].text == "^")) ||
             (firstTok == "^" && tokens_[begin + 1].text == "~"))) {
            const std::string combOp = firstTok + tokens_[begin + 1].text;
            auto sub = parseExprAst(begin + 2, end, state, expandingWires);
            if (!sub || sub->kind == ExprKind::Unknown) return makeUnknown();
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprKind::Unary; n->op = combOp; n->width = 1; n->isSigned = false; n->sized = true;
            n->lhs = std::move(sub);
            return n;
        }
        if ((firstTok == "!" || firstTok == "~" || firstTok == "+" || firstTok == "-" ||
             firstTok == "|" || firstTok == "&" || firstTok == "^" ||
             firstTok == "~|" || firstTok == "~&" || firstTok == "~^" || firstTok == "^~") &&
            begin + 1 < end) {
            auto sub = parseExprAst(begin + 1, end, state, expandingWires);
            if (!sub || sub->kind == ExprKind::Unknown) return makeUnknown();
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprKind::Unary;
            n->op = firstTok;
            const bool oneBit = (firstTok == "!" || isReductionOp(firstTok));
            n->width = oneBit ? 1 : sub->width;
            n->isSigned = oneBit ? false : sub->isSigned;
            n->sized = oneBit ? true : sub->sized;
            n->lhs = std::move(sub);
            return n;
        }

        // Helper for chained postfix slices `[...][...]`
        auto applyPostfixSlices = [&](std::shared_ptr<ExprNode> cur,
                                      std::size_t pos,
                                      const SignalType* firstSigType) -> std::shared_ptr<ExprNode> {
            const SignalType* sigT = firstSigType;
            while (pos < end && tokens_[pos].text == "[") {
                const auto nextPos = afterBalanced(pos, "[", "]");
                if (nextPos <= pos || nextPos > end) return makeUnknown();
                cur = parsePostfixSlice(cur, pos, nextPos, state, expandingWires, sigT);
                if (!cur || cur->kind == ExprKind::Unknown) return makeUnknown();
                sigT = nullptr;
                pos = nextPos;
            }
            return (pos == end) ? cur : makeUnknown();
        };

        // 12. Postfix slice(s) on parenthesized expression `(expr)[...]`
        if (firstTok == "(") {
            const auto afterP = afterBalanced(begin, "(", ")");
            if (afterP < end && tokens_[afterP].text == "[") {
                auto inner = parseExprAst(begin + 1, afterP - 1, state, expandingWires);
                return applyPostfixSlices(inner, afterP, nullptr);
            }
        }

        // 13. Concatenation `{e1, e2, ...}` and Replication `{N{e1, ...}}` (with optional postfix slice)
        if (firstTok == "{") {
            const auto afterBrace = afterBalanced(begin, "{", "}");
            if (afterBrace == end || (afterBrace < end && tokens_[afterBrace].text == "[")) {
            const auto* params = currentModuleScope_ ? &currentModuleScope_->params : nullptr;
            // Check for replication `{N{...}}`
            int d = 0;
            std::optional<std::size_t> innerBrace;
            bool hasTopComma = false;
            for (std::size_t k = begin + 1; k + 1 < afterBrace; ++k) {
                const auto& t = tokens_[k].text;
                if (d == 0 && t == ",") { hasTopComma = true; break; }
                if (d == 0 && t == "{" && k > begin + 1) {
                    if (afterBalanced(k, "{", "}") == afterBrace - 1) {
                        innerBrace = k;
                    }
                    break;
                }
                if (t == "(" || t == "[" || t == "{") ++d;
                else if (t == ")" || t == "]" || t == "}") --d;
            }

            std::size_t itemsBegin = begin + 1;
            std::size_t itemsEnd = afterBrace - 1;
            int repCount = 1;
            if (!hasTopComma && innerBrace) {
                const auto repVal = evalConstExpr(begin + 1, *innerBrace, params);
                if (!repVal || *repVal <= 0 || *repVal > 64) return makeUnknown();
                repCount = static_cast<int>(*repVal);
                itemsBegin = *innerBrace + 1;
                itemsEnd = afterBrace - 2;
            }

            auto n = std::make_shared<ExprNode>();
            n->kind = ExprKind::Concat;
            n->repeatCount = repCount;
            n->isSigned = false;
            n->sized = true;
            std::size_t itemStart = itemsBegin;
            int nest = 0;
            int sumW = 0;
            for (std::size_t k = itemsBegin; k <= itemsEnd; ++k) {
                const bool atEnd = (k == itemsEnd);
                if (!atEnd) {
                    const auto& t = tokens_[k].text;
                    if (t == "(" || t == "[" || t == "{") { ++nest; continue; }
                    if (t == ")" || t == "]" || t == "}") { --nest; continue; }
                    if (nest != 0 || t != ",") continue;
                }
                auto child = parseExprAst(itemStart, k, state, expandingWires);
                if (!child || child->kind == ExprKind::Unknown) return makeUnknown();
                const int cw = selfWidth(child);
                if (cw <= 0 || sumW + cw > 64) return makeUnknown();
                sumW += cw;
                n->children.push_back(std::move(child));
                itemStart = k + 1;
            }
            if (n->children.empty() || sumW * repCount > 64) return makeUnknown();
            n->width = sumW * repCount;
            if (afterBrace == end) return n;
            return applyPostfixSlices(n, afterBrace, nullptr);
            }
        }

        // 14. Primary: number literal (including '1 fill-all-ones and '0)
        if (begin + 1 == end && tokens_[begin].kind == parser::HdlTokenKind::Number) {
            const auto lit = parseNumberLiteralFull(tokens_[begin].text);
            if (!lit) return makeUnknown();
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprKind::Const;
            n->constVal = lit->value;
            n->width = lit->width;
            n->isSigned = lit->isSigned;
            n->sized = lit->sized;
            n->isFillAllOnes = lit->isFillAllOnes;
            return n;
        }

        // 15. Primary: `$signed(expr)` / `$unsigned(expr)`, parameter constant, wire/blocking alias, signal, or slice
        if (tokens_[begin].kind == parser::HdlTokenKind::Identifier) {
            const std::string& id = tokens_[begin].text;

            // System signedness casts `$signed(...)` / `$unsigned(...)`
            if ((id == "$signed" || id == "$unsigned") && begin + 1 < end && tokens_[begin + 1].text == "(") {
                const auto afterP = afterBalanced(begin + 1, "(", ")");
                if (afterP <= end && afterP > begin + 3) {
                    auto inner = parseExprAst(begin + 2, afterP - 1, state, expandingWires);
                    if (!inner || inner->kind == ExprKind::Unknown) return makeUnknown();
                    auto n = std::make_shared<ExprNode>();
                    n->kind = ExprKind::Cast;
                    n->op = id;
                    n->lhs = std::move(inner);
                    n->width = selfWidth(n->lhs);
                    n->isSigned = (id == "$signed");
                    n->sized = true;
                    if (afterP == end) return n;
                    if (tokens_[afterP].text == "[") {
                        return applyPostfixSlices(n, afterP, nullptr);
                    }
                }
                return makeUnknown();
            }

            // Other function calls `foo(...)` -> Unknown
            if (begin + 1 < end && tokens_[begin + 1].text == "(") return makeUnknown();

            // Parameter constant
            const auto* params = currentModuleScope_ ? &currentModuleScope_->params : nullptr;
            if (begin + 1 == end && params) {
                if (const auto pit = params->find(id); pit != params->end()) {
                    auto n = std::make_shared<ExprNode>();
                    n->kind = ExprKind::Const;
                    n->constVal = static_cast<std::uint64_t>(pit->second);
                    n->width = 0;
                    n->isSigned = true;
                    n->sized = false;
                    if (currentModuleScope_) {
                        if (const auto tit = currentModuleScope_->signalTypes.find(id);
                            tit != currentModuleScope_->signalTypes.end()) {
                            n->width = tit->second.width;
                            n->isSigned = tit->second.isSigned;
                            n->sized = true;
                            n->constVal &= widthMask(n->width);
                        }
                    }
                    return n;
                }
            }

            // Resolve base signal node (blocking SSA binding -> continuous wire alias -> versioned Var)
            const SignalType* sigTypePtr = nullptr;
            SignalType defaultSigType{};
            if (currentModuleScope_) {
                if (const auto tit = currentModuleScope_->signalTypes.find(id);
                    tit != currentModuleScope_->signalTypes.end()) {
                    sigTypePtr = &tit->second;
                }
            }
            const SignalType sigType = sigTypePtr ? *sigTypePtr : defaultSigType;

            auto buildBaseSignalNode = [&]() -> std::shared_ptr<ExprNode> {
                const std::string vKey = state ? state->currentVersionKey(id) : (id + "@0");
                if (state) {
                    if (const auto bit = state->blockingBindings.find(vKey); bit != state->blockingBindings.end()) {
                        return bit->second;
                    }
                }
                const bool atInitialVersion = (!state || state->blockingVersion.find(id) == state->blockingVersion.end());
                if (atInitialVersion && currentModuleScope_ && !expandingWires.contains(id)) {
                    const auto dit = currentModuleScope_->wireDriverCount.find(id);
                    const auto wit = currentModuleScope_->wireExprs.find(id);
                    const bool procWritten = currentModuleScope_->proceduralTargets.contains(id);
                    if (!procWritten && dit != currentModuleScope_->wireDriverCount.end() && dit->second == 1 &&
                        wit != currentModuleScope_->wireExprs.end()) {
                        expandingWires.insert(id);
                        auto rhsAst = parseExprAst(wit->second.first, wit->second.second, state, expandingWires);
                        expandingWires.erase(id);
                        if (rhsAst && !exprContainsUnknown(rhsAst)) {
                            auto cast = std::make_shared<ExprNode>();
                            cast->kind = ExprKind::AssignCast;
                            cast->lhs = std::move(rhsAst);
                            cast->width = std::max(1, sigType.width);
                            cast->isSigned = sigType.isSigned;
                            cast->sized = true;
                            return cast;
                        }
                    }
                }
                auto n = std::make_shared<ExprNode>();
                n->kind = ExprKind::Var;
                n->varKey = vKey;
                n->baseSig = id;
                n->width = std::max(1, sigType.width);
                n->isSigned = sigType.isSigned;
                n->sized = true;
                return n;
            };

            if (begin + 1 == end) {
                return buildBaseSignalNode();
            }

            if (tokens_[begin + 1].text == "[") {
                auto baseNode = buildBaseSignalNode();
                return applyPostfixSlices(baseNode, begin + 1, &sigType);
            }
        }
        return makeUnknown();
    }

    std::shared_ptr<ExprNode> parseConditionAst(std::size_t begin, std::size_t end,
                                                const PathState* state) const {
        std::set<std::string> expanding;
        return parseExprAst(begin, end, state, expanding);
    }

    std::pair<ConditionGuard, std::optional<ConditionGuard>> parseIfCondition(
        std::size_t begin, std::size_t end, const PathState* state) const {
        ConditionGuard thenG;
        auto ast = parseConditionAst(begin, end, state);
        auto addFlattened = [&](auto&& self, const std::shared_ptr<ExprNode>& n) -> void {
            if (!n) { thenG.hasUnknown = true; return; }
            if (n->kind == ExprKind::Binary && n->op == "&&") {
                self(self, n->lhs);
                self(self, n->rhs);
                return;
            }
            thenG.addClause(n);
        };
        addFlattened(addFlattened, ast);

        std::optional<ConditionGuard> elseG;
        if (!thenG.hasUnknown && ast) {
            auto negNode = std::make_shared<ExprNode>();
            negNode->kind = ExprKind::Unary;
            negNode->op = "!";
            negNode->width = 1;
            negNode->sized = true;
            negNode->lhs = ast;
            ConditionGuard eg;
            eg.addClause(negNode);
            elseG = std::move(eg);
        }
        return {std::move(thenG), std::move(elseG)};
    }

    ModuleScope buildModuleScope(std::size_t m, std::size_t mEnd,
                                 const ResolvedModuleParamEnv& env) const {
        static const std::set<std::string> declKeywords{
            "input", "output", "inout", "reg", "logic", "wire", "bit", "integer", "int",
            "parameter", "localparam"
        };
        static const std::set<std::string> skipKeywords{
            "input", "output", "inout", "reg", "logic", "wire", "bit", "signed", "unsigned",
            "var", "tri", "integer", "int", "parameter", "localparam"
        };
        ModuleScope scope{m, mEnd, {}, {}, {}, {}, {}};

        // Detect ANSI #(...) parameter port list so we follow IEEE 1800 §6.20.1:
        // body `parameter` declarations in a module with ANSI `#(...)` are non-overridable localparams.
        std::size_t ansiBegin = mEnd;
        std::size_t ansiEnd = mEnd;
        {
            std::size_t cursor = m + 1;
            if (cursor < mEnd && (tokens_[cursor].text == "automatic" || tokens_[cursor].text == "static")) ++cursor;
            if (cursor < mEnd) ++cursor; // module name
            while (cursor < mEnd && tokens_[cursor].text == "import") {
                while (cursor < mEnd && tokens_[cursor].text != ";") ++cursor;
                if (cursor < mEnd) ++cursor;
            }
            if (cursor + 1 < mEnd && tokens_[cursor].text == "#" && tokens_[cursor + 1].text == "(") {
                ansiBegin = cursor + 1;
                ansiEnd = afterBalanced(ansiBegin, "(", ")");
                if (ansiEnd > mEnd) ansiEnd = mEnd;
            }
        }
        const bool hasAnsiParamList = (ansiBegin < ansiEnd);

        // Pass 1: collect parameter / localparam constants under this instance's parameter environment.
        auto processParamItem = [&](const std::string& name, bool isOverridable,
                                    std::size_t valBegin, std::size_t valEnd,
                                    const SignalType& declType) {
            if (declType.width > 0) scope.signalTypes[name] = declType;
            if (isOverridable) {
                if (env.unknownParams.contains(name)) {
                    scope.params.erase(name);
                    return;
                }
                if (const auto oit = env.overrides.find(name); oit != env.overrides.end()) {
                    scope.params[name] = oit->second;
                    return;
                }
            }
            if (valBegin < valEnd) {
                if (const auto val = evalConstExpr(valBegin, valEnd, &scope.params)) {
                    scope.params[name] = *val;
                } else {
                    scope.params.erase(name);
                }
            } else {
                scope.params.erase(name);
            }
        };

        auto scanParamRange = [&](std::size_t start, std::size_t stop, bool defaultOverridable) {
            bool curOverridable = defaultOverridable;
            int depth = 0;
            SignalType declType{0, false, 0, 0, true};
            for (std::size_t c = start; c < stop; ++c) {
                const auto& t = tokens_[c].text;
                if (depth == 0 && (t == ";" || t == ")")) break;
                if (depth == 0 && t == "parameter") {
                    curOverridable = defaultOverridable;
                    declType = SignalType{0, false, 0, 0, true};
                    continue;
                }
                if (depth == 0 && t == "localparam") {
                    curOverridable = false;
                    declType = SignalType{0, false, 0, 0, true};
                    continue;
                }
                if (depth == 0 && t == "signed") { declType.isSigned = true; continue; }
                if (depth == 0 && t == "bit") { if (declType.width == 0) declType.width = 1; continue; }
                if (depth == 0 && (t == "integer" || t == "int")) {
                    declType.width = 32; declType.isSigned = true; declType.msb = 31; continue;
                }
                if (depth == 0 && t == "[") {
                    const auto close = afterBalanced(c, "[", "]");
                    if (close <= stop && close > c + 2) {
                        for (std::size_t k = c + 1; k < close - 1; ++k) {
                            if (tokens_[k].text == ":") {
                                const auto l = evalConstExpr(c + 1, k, &scope.params);
                                const auto r = evalConstExpr(k + 1, close - 1, &scope.params);
                                if (l && r) {
                                    const auto w = std::abs(*l - *r) + 1;
                                    if (w > 0 && w <= 64) {
                                        declType.width = static_cast<int>(w);
                                        declType.msb = static_cast<int>(*l);
                                        declType.lsb = static_cast<int>(*r);
                                        declType.descending = (*l >= *r);
                                    }
                                }
                                break;
                            }
                        }
                        c = close - 1;
                        continue;
                    }
                }
                if (t == "(" || t == "[" || t == "{") { ++depth; continue; }
                if (t == ")" || t == "]" || t == "}") { --depth; continue; }
                if (depth == 0 && t == "=" && c > start &&
                    tokens_[c - 1].kind == parser::HdlTokenKind::Identifier) {
                    const std::string name = tokens_[c - 1].text;
                    std::size_t vEnd = c + 1;
                    int vd = 0;
                    while (vEnd < stop) {
                        const auto& vt = tokens_[vEnd].text;
                        if (vd == 0 && (vt == "," || vt == ";" || vt == ")")) break;
                        if (vt == "(" || vt == "[" || vt == "{") ++vd;
                        else if (vt == ")" || vt == "]" || vt == "}") --vd;
                        ++vEnd;
                    }
                    processParamItem(name, curOverridable, c + 1, vEnd, declType);
                    c = vEnd > c ? vEnd - 1 : c;
                } else if (depth == 0 && defaultOverridable &&
                           tokens_[c].kind == parser::HdlTokenKind::Identifier &&
                           !skipKeywords.contains(t) &&
                           (c + 1 >= stop || tokens_[c + 1].text == "," || tokens_[c + 1].text == ")")) {
                    // Parameter without default value in ANSI header (e.g. `#(parameter int MODE)`)
                    processParamItem(t, curOverridable, 0, 0, declType);
                }
            }
        };

        if (hasAnsiParamList) {
            scanParamRange(ansiBegin + 1, ansiEnd - 1, true);
        }
        const std::size_t bodyStart = hasAnsiParamList ? ansiEnd : (m + 1);
        for (std::size_t i = bodyStart; i < mEnd; ++i) {
            if (tokens_[i].text != "parameter" && tokens_[i].text != "localparam") continue;
            const bool isOverridable = (tokens_[i].text == "parameter" && !hasAnsiParamList);
            std::size_t stmtEnd = i + 1;
            int d = 0;
            while (stmtEnd < mEnd) {
                const auto& st = tokens_[stmtEnd].text;
                if (d == 0 && (st == ";" || st == ")")) break;
                if (st == "(" || st == "[" || st == "{") ++d;
                else if (st == ")" || st == "]" || st == "}") --d;
                ++stmtEnd;
            }
            scanParamRange(i + 1, stmtEnd, isOverridable);
            i = stmtEnd;
        }

        // Pass 2: collect signal widths, signedness, ranges, AND `wire w = expr;` initializers
            for (std::size_t i = m + 1; i < mEnd; ++i) {
                const auto& kw = tokens_[i].text;
                if (!declKeywords.contains(kw) || kw == "parameter" || kw == "localparam") continue;
                const bool isWireDecl = (kw == "wire");
                SignalType st{1, (kw == "integer" || kw == "int"), 0, 0, true};
                if (kw == "integer" || kw == "int") { st.width = 32; st.msb = 31; }
                std::size_t k = i + 1;
                bool sawWire = isWireDecl;
                while (k < mEnd) {
                    const auto& t = tokens_[k].text;
                    if (t == "signed") { st.isSigned = true; ++k; continue; }
                    if (t == "unsigned") { st.isSigned = false; ++k; continue; }
                    if (t == "wire") { sawWire = true; ++k; continue; }
                    if (t == "reg" || t == "logic" || t == "bit" || t == "var") { ++k; continue; }
                    if (t == "integer" || t == "int") { st.width = 32; st.isSigned = true; st.msb = 31; st.lsb = 0; ++k; continue; }
                    if (t == "[") {
                        const auto close = afterBalanced(k, "[", "]");
                        if (close <= mEnd && close > k + 2) {
                            for (std::size_t c = k + 1; c < close - 1; ++c) {
                                if (tokens_[c].text == ":") {
                                    const auto l = evalConstExpr(k + 1, c, &scope.params);
                                    const auto r = evalConstExpr(c + 1, close - 1, &scope.params);
                                    if (l && r) {
                                        const auto w = std::abs(*l - *r) + 1;
                                        if (w > 0 && w <= 64) {
                                            st.width = static_cast<int>(w);
                                            st.msb = static_cast<int>(*l);
                                            st.lsb = static_cast<int>(*r);
                                            st.descending = (*l >= *r);
                                        }
                                    }
                                    break;
                                }
                            }
                            k = close;
                            continue;
                        }
                    }
                    break;
                }
                int depth = 0;
                std::string lastIdent;
                for (; k < mEnd; ++k) {
                    const auto& t = tokens_[k].text;
                    if (depth == 0 && (t == ";" || t == ")")) break;
                    if (depth == 0 && (t == "input" || t == "output" || t == "inout")) {
                        --k;
                        break;
                    }
                    if (t == "(" || t == "[" || t == "{") { ++depth; continue; }
                    if (t == ")" || t == "]" || t == "}") { --depth; continue; }
                    if (depth != 0) continue;
                    if (t == "=") {
                        const std::size_t rhsBegin = k + 1;
                        while (k + 1 < mEnd) {
                            const auto& nt = tokens_[k + 1].text;
                            if (depth == 0 && (nt == "," || nt == ";" || nt == ")")) break;
                            if (nt == "(" || nt == "[" || nt == "{") ++depth;
                            else if (nt == ")" || nt == "]" || nt == "}") --depth;
                            ++k;
                        }
                        const std::size_t rhsEnd = k + 1;
                        if (sawWire && !lastIdent.empty() && rhsBegin < rhsEnd) {
                            scope.wireDriverCount[lastIdent] += 1;
                            scope.wireExprs[lastIdent] = {rhsBegin, rhsEnd};
                        }
                        continue;
                    }
                    if (tokens_[k].kind == parser::HdlTokenKind::Identifier && !skipKeywords.contains(t)) {
                        scope.signalTypes[t] = st;
                        lastIdent = t;
                    }
                }
                i = k;
            }

            // Pass 3: collect continuous `assign w = expr;` aliases (mark sliced/multi-driven as multi-driver)
            for (std::size_t i = m + 1; i + 3 < mEnd; ++i) {
                if (tokens_[i].text != "assign") continue;
                std::size_t k = i + 1;
                if (k < mEnd && tokens_[k].text == "#") {
                    ++k;
                    if (k < mEnd && tokens_[k].text == "(") k = afterBalanced(k, "(", ")");
                    else ++k;
                }
                if (k + 2 < mEnd && tokens_[k].kind == parser::HdlTokenKind::Identifier) {
                    const std::string lhsName = tokens_[k].text;
                    if (tokens_[k + 1].text == "=") {
                        const std::size_t rhsBegin = k + 2;
                        std::size_t rhsEnd = rhsBegin;
                        int d = 0;
                        while (rhsEnd < mEnd) {
                            const auto& rt = tokens_[rhsEnd].text;
                            if (d == 0 && (rt == ";" || rt == ",")) break;
                            if (rt == "(" || rt == "[" || rt == "{") ++d;
                            else if (rt == ")" || rt == "]" || rt == "}") --d;
                            ++rhsEnd;
                        }
                        if (rhsBegin < rhsEnd) {
                            scope.wireDriverCount[lhsName] += 1;
                            scope.wireExprs[lhsName] = {rhsBegin, rhsEnd};
                        }
                        i = rhsEnd;
                    } else if (tokens_[k + 1].text == "[") {
                        scope.wireDriverCount[lhsName] += 2;
                    }
                }
            }

            // Pass 4: record signals assigned inside always blocks so procedural vars are never treated as static wires.
            // Track parenDepth and RHS state so relational `<=` inside `if (alias <= 5)` or `q = (alias <= 5)` is NOT misclassified!
            for (std::size_t i = m + 1; i < mEnd; ++i) {
                const auto& w = tokens_[i].text;
                if (w != "always" && w != "always_comb" && w != "always_ff" && w != "always_latch") continue;
                std::size_t k = i + 1;
                if (k < mEnd && tokens_[k].text == "@") {
                    ++k;
                    if (k < mEnd && tokens_[k].text == "(") k = afterBalanced(k, "(", ")");
                    else if (k < mEnd && tokens_[k].text == "*") ++k;
                }
                int beginDepth = 0;
                int parenDepth = 0;
                bool sawStmt = false;
                bool inRhs = false;
                for (; k < mEnd; ++k) {
                    const auto& tk = tokens_[k].text;
                    if (tk == "(") { ++parenDepth; continue; }
                    if (tk == ")") {
                        if (parenDepth > 0) --parenDepth;
                        if (parenDepth == 0) inRhs = false;
                        continue;
                    }
                    if (parenDepth > 0) continue;
                    if (tk == "begin" || tk == "case" || tk == "casex" || tk == "casez") {
                        ++beginDepth;
                        sawStmt = true;
                        inRhs = false;
                        continue;
                    }
                    if (tk == "end" || tk == "endcase") {
                        if (beginDepth > 0) --beginDepth;
                        inRhs = false;
                        if (beginDepth == 0 && sawStmt) { ++k; break; }
                        continue;
                    }
                    if (tk == "else" || tk == ":") {
                        inRhs = false;
                        continue;
                    }
                    if (tk == ";") {
                        inRhs = false;
                        if (beginDepth == 0) { ++k; break; }
                        continue;
                    }
                    if (!inRhs && tokens_[k].kind == parser::HdlTokenKind::Identifier) {
                        std::size_t look = k + 1;
                        while (look < mEnd && tokens_[look].text == "[") {
                            look = afterBalanced(look, "[", "]");
                        }
                        if (look < mEnd && (tokens_[look].text == "=" || tokens_[look].text == "<=")) {
                            scope.proceduralTargets.insert(tk);
                            inRhs = true;
                            k = look;
                            continue;
                        }
                    }
                }
                i = (k > i) ? (k - 1) : i;
            }

        return scope;
    }

    bool collectLValueTargets(std::size_t begin, std::size_t end,
                              std::vector<LValueTarget>& out, int depth,
                              const PathState* state) const {
        using parser::HdlTokenKind;
        const auto* params = currentModuleScope_ ? &currentModuleScope_->params : nullptr;
        if (begin >= end || depth > 64) return false;
        if (tokens_[begin].text == "{") {
            if (afterBalanced(begin, "{", "}") != end) return false;
            std::size_t itemStart = begin + 1;
            int nest = 0;
            for (std::size_t i = begin + 1; i + 1 < end; ++i) {
                const auto& t = tokens_[i].text;
                if (t == "{" || t == "[" || t == "(") ++nest;
                else if (t == "}" || t == "]" || t == ")") --nest;
                else if (nest == 0 && t == ",") {
                    if (!collectLValueTargets(itemStart, i, out, depth + 1, state)) return false;
                    itemStart = i + 1;
                }
            }
            return collectLValueTargets(itemStart, end - 1, out, depth + 1, state);
        }
        if (tokens_[begin].kind != HdlTokenKind::Identifier) return false;
        const std::string sig = tokens_[begin].text;
        if (begin + 1 == end) {
            out.push_back({sig, true, false, 0, 0, {}, {}, nullptr, nullptr});
            return true;
        }
        if (tokens_[begin + 1].text != "[") return false;
        const auto afterBracket = afterBalanced(begin + 1, "[", "]");
        if (afterBracket != end) {
            std::set<std::string> deps;
            const auto symKey = canonicalTokens(begin + 1, end, deps, state);
            out.push_back({sig, false, true, 0, 0, symKey, std::move(deps), nullptr, nullptr});
            return true;
        }
        const std::size_t innerBegin = begin + 2;
        const std::size_t innerEnd = end - 1;
        int nest = 0;
        for (std::size_t i = innerBegin; i < innerEnd; ++i) {
            const auto& t = tokens_[i].text;
            if (t == "(" || t == "[" || t == "{") { ++nest; continue; }
            if (t == ")" || t == "]" || t == "}") { --nest; continue; }
            if (nest != 0) continue;
            if (t == "+:" || t == "-:") {
                const auto base = evalConstExpr(innerBegin, i, params);
                const auto width = evalConstExpr(i + 1, innerEnd, params);
                if (base && width && *width > 0) {
                    const std::int64_t lo = (t == "+:") ? *base : (*base - *width + 1);
                    const std::int64_t hi = (t == "+:") ? (*base + *width - 1) : *base;
                    out.push_back({sig, false, false, std::min(lo, hi), std::max(lo, hi), {}, {}, nullptr, nullptr});
                    return true;
                }
                std::set<std::string> deps;
                const auto symKey = canonicalTokens(begin + 1, end, deps, state);
                std::shared_ptr<ExprNode> loE, hiE;
                if (width && *width > 0) {
                    auto baseAst = parseConditionAst(innerBegin, i, state);
                    if (baseAst && !exprContainsUnknown(baseAst)) {
                        auto wMinus1 = makeConstNode(*width - 1, 32, true);
                        if (t == "+:") {
                            loE = baseAst;
                            hiE = (*width == 1) ? baseAst : makeBinaryNode("+", baseAst, wMinus1);
                        } else {
                            hiE = baseAst;
                            loE = (*width == 1) ? baseAst : makeBinaryNode("-", baseAst, wMinus1);
                        }
                    }
                }
                out.push_back({sig, false, true, 0, 0, symKey, std::move(deps), std::move(loE), std::move(hiE)});
                return true;
            }
            if (t == ":") {
                if (i > innerBegin && (tokens_[i - 1].text == "+" || tokens_[i - 1].text == "-")) {
                    const bool plus = tokens_[i - 1].text == "+";
                    const auto base = evalConstExpr(innerBegin, i - 1, params);
                    const auto width = evalConstExpr(i + 1, innerEnd, params);
                    if (base && width && *width > 0) {
                        const std::int64_t lo = plus ? *base : (*base - *width + 1);
                        const std::int64_t hi = plus ? (*base + *width - 1) : *base;
                        out.push_back({sig, false, false, std::min(lo, hi), std::max(lo, hi), {}, {}, nullptr, nullptr});
                        return true;
                    }
                    std::set<std::string> deps;
                    const auto symKey = canonicalTokens(begin + 1, end, deps, state);
                    std::shared_ptr<ExprNode> loE, hiE;
                    if (width && *width > 0) {
                        auto baseAst = parseConditionAst(innerBegin, i - 1, state);
                        if (baseAst && !exprContainsUnknown(baseAst)) {
                            auto wMinus1 = makeConstNode(*width - 1, 32, true);
                            if (plus) {
                                loE = baseAst;
                                hiE = (*width == 1) ? baseAst : makeBinaryNode("+", baseAst, wMinus1);
                            } else {
                                hiE = baseAst;
                                loE = (*width == 1) ? baseAst : makeBinaryNode("-", baseAst, wMinus1);
                            }
                        }
                    }
                    out.push_back({sig, false, true, 0, 0, symKey, std::move(deps), std::move(loE), std::move(hiE)});
                    return true;
                }
                const auto lhs = evalConstExpr(innerBegin, i, params);
                const auto rhs = evalConstExpr(i + 1, innerEnd, params);
                if (lhs && rhs) {
                    out.push_back({sig, false, false, std::min(*lhs, *rhs), std::max(*lhs, *rhs), {}, {}, nullptr, nullptr});
                    return true;
                }
                std::set<std::string> deps;
                const auto symKey = canonicalTokens(begin + 1, end, deps, state);
                out.push_back({sig, false, true, 0, 0, symKey, std::move(deps), nullptr, nullptr});
                return true;
            }
        }
        if (const auto bit = evalConstExpr(innerBegin, innerEnd, params)) {
            out.push_back({sig, false, false, *bit, *bit, {}, {}, nullptr, nullptr});
            return true;
        }
        std::set<std::string> deps;
        const auto symKey = canonicalTokens(begin + 1, end, deps, state);
        auto idxAst = parseConditionAst(innerBegin, innerEnd, state);
        std::shared_ptr<ExprNode> loE, hiE;
        if (idxAst && !exprContainsUnknown(idxAst)) {
            loE = idxAst;
            hiE = idxAst;
        }
        out.push_back({sig, false, true, 0, 0, symKey, std::move(deps), std::move(loE), std::move(hiE)});
        return true;
    }

    // Check whether dynamic/constant target ranges overlap under combined guards.
    static GuardRelation checkTargetOverlapUnderGuards(const LValueTarget& t,
                                                       const WriteSet& prev,
                                                       const ConditionGuard& prevGuard,
                                                       const ConditionGuard& curGuard,
                                                       bool prevIsDefinite) {
        // Check guard compatibility first for guarded writes
        GuardRelation baseGuardRel = GuardRelation::Intersect;
        if (prevIsDefinite) {
            if (curGuard.contradictory) {
                baseGuardRel = GuardRelation::Disjoint;
            } else if (!curGuard.empty() && !curGuard.hasUnknown) {
                const ConditionGuard emptyG;
                if (ConditionGuard::checkIntersection(emptyG, curGuard, false) == GuardRelation::Disjoint) {
                    baseGuardRel = GuardRelation::Disjoint;
                }
            }
        } else {
            baseGuardRel = ConditionGuard::checkIntersection(prevGuard, curGuard);
        }
        if (baseGuardRel == GuardRelation::Disjoint) return GuardRelation::Disjoint;

        // 1. Whole-signal overlap
        if (t.whole || prev.whole) {
            return prev.overlapsWhole() ? baseGuardRel : GuardRelation::Disjoint;
        }

        // 2. Constant interval vs constant interval
        if (!t.dynamic && prev.overlapsInterval(t.lo, t.hi)) {
            return baseGuardRel;
        }

        // 3. Exact same canonical versioned dynamic index expression
        if (t.dynamic && !t.symbolicExpr.empty() && prev.indexed.contains(t.symbolicExpr)) {
            return baseGuardRel;
        }

        // 4. Symbolic range overlap `(lo1 <= hi2) && (lo2 <= hi1)` checked via exact bit-vector solver!
        auto checkRangePair = [&](const std::shared_ptr<ExprNode>& lo1,
                                  const std::shared_ptr<ExprNode>& hi1,
                                  const std::shared_ptr<ExprNode>& lo2,
                                  const std::shared_ptr<ExprNode>& hi2) -> GuardRelation {
            if (!lo1 || !hi1 || !lo2 || !hi2) return GuardRelation::Unknown;
            std::set<std::string> v1, v2, gv;
            collectExprVars(lo1, v1); collectExprVars(hi1, v1);
            collectExprVars(lo2, v2); collectExprVars(hi2, v2);
            for (const auto& c : prevGuard.clauses) collectExprVars(c, gv);
            for (const auto& c : curGuard.clauses) collectExprVars(c, gv);

            // Conservative check: two distinct unconstrained dynamic index variables (e.g. `q[i]=a; q[j]=b;`)
            // that share no variable and are not pinned by guards remain Unknown (never false-positive!).
            if (!v1.empty() && !v2.empty()) {
                bool shares = false;
                for (const auto& x : v1) if (v2.contains(x)) { shares = true; break; }
                bool bothConstrained = true;
                for (const auto& x : v1) if (!gv.contains(x)) { bothConstrained = false; break; }
                for (const auto& x : v2) if (!gv.contains(x)) { bothConstrained = false; break; }
                if (!shares && !bothConstrained) return GuardRelation::Unknown;
            }
            // Also if one side is dynamic and other is constant, require the dynamic index variable to be
            // constrained by the active/prev guards (so unconditional `q[i]=a; q[2]=b;` stays conservative Unknown!).
            if (v1.empty() != v2.empty()) {
                const auto& dynVars = v1.empty() ? v2 : v1;
                bool constrained = false;
                for (const auto& x : dynVars) if (gv.contains(x)) { constrained = true; break; }
                if (!constrained) return GuardRelation::Unknown;
            }

            ConditionGuard combined = prevGuard;
            combined.mergeFrom(curGuard);
            ConditionGuard overlapCond;
            overlapCond.addClause(makeBinaryNode("<=", lo1, hi2));
            overlapCond.addClause(makeBinaryNode("<=", lo2, hi1));
            return ConditionGuard::checkIntersection(combined, overlapCond, false);
        };

        auto tLo = t.dynamic ? t.loExpr : makeConstNode(t.lo, 32, true);
        auto tHi = t.dynamic ? t.hiExpr : makeConstNode(t.hi, 32, true);

        if (t.dynamic && tLo && tHi) {
            for (const auto& iv : prev.intervals) {
                const auto rel = checkRangePair(makeConstNode(iv.lo, 32, true), makeConstNode(iv.hi, 32, true), tLo, tHi);
                if (rel == GuardRelation::Intersect) return GuardRelation::Intersect;
            }
            for (const auto& [_, iw] : prev.indexed) {
                const auto rel = checkRangePair(iw.loExpr, iw.hiExpr, tLo, tHi);
                if (rel == GuardRelation::Intersect) return GuardRelation::Intersect;
            }
        } else if (!t.dynamic) {
            for (const auto& [_, iw] : prev.indexed) {
                const auto rel = checkRangePair(iw.loExpr, iw.hiExpr, tLo, tHi);
                if (rel == GuardRelation::Intersect) return GuardRelation::Intersect;
            }
        }
        return GuardRelation::Disjoint;
    }

    static bool targetOverlapsWriteMap(const LValueTarget& t,
                                       const WriteMap& wm,
                                       const ConditionGuard& prevGuard,
                                       const ConditionGuard& curGuard,
                                       bool prevIsDefinite) {
        const auto it = wm.find(t.signal);
        if (it == wm.end()) return false;
        return checkTargetOverlapUnderGuards(t, it->second, prevGuard, curGuard, prevIsDefinite)
               == GuardRelation::Intersect;
    }

    static void recordTargetIntoWriteMap(const LValueTarget& t, WriteMap& wm) {
        if (t.whole) wm[t.signal].addWhole();
        else if (t.dynamic) {
            if (!t.symbolicExpr.empty()) {
                wm[t.signal].addIndexed({t.symbolicExpr, t.symbolicDeps, t.loExpr, t.hiExpr});
            }
        } else {
            wm[t.signal].addInterval(t.lo, t.hi);
        }
    }

    std::shared_ptr<ExprNode> signalExprInState(const std::string& sig, const PathState& state) const {
        const std::string vk = state.currentVersionKey(sig);
        if (const auto bit = state.blockingBindings.find(vk); bit != state.blockingBindings.end()) {
            return bit->second;
        }
        auto n = std::make_shared<ExprNode>();
        n->kind = ExprKind::Var;
        n->varKey = vk;
        n->baseSig = sig;
        if (currentModuleScope_) {
            if (const auto tit = currentModuleScope_->signalTypes.find(sig);
                tit != currentModuleScope_->signalTypes.end()) {
                n->width = std::max(1, tit->second.width);
                n->isSigned = tit->second.isSigned;
            }
        }
        n->sized = true;
        return n;
    }

    [[nodiscard]] std::size_t parseCase(std::size_t begin, PathState& state,
                                        const ConditionGuard& activeGuard,
                                        const std::vector<BranchStep>& branchSteps, int depth) {
        std::size_t cursor = begin + 1;
        if (cursor >= tokens_.size() || tokens_[cursor].text != "(") return tokens_.size();
        const std::size_t selOpen = cursor;
        cursor = afterBalanced(cursor, "(", ")");
        if (cursor >= tokens_.size()) return tokens_.size();
        const auto selAst = parseConditionAst(selOpen + 1, cursor - 1, &state);
        const bool isCaseWildcard = (tokens_[begin].text == "casex" || tokens_[begin].text == "casez");

        std::vector<WriteMap> branchDefinite;
        std::set<std::string> allBranchBlockingMod;
        bool hasDefault = false;
        std::size_t nonDefaultArmCount = 0;
        std::vector<std::shared_ptr<ExprNode>> priorArmConds;
        bool anyPriorArmUnknown = false;

        while (cursor < tokens_.size()) {
            cursor = skipAttributes(cursor);
            if (cursor >= tokens_.size() || tokens_[cursor].text == "endcase") break;
            const auto labelBegin = cursor;
            int nest = 0;
            int ternary = 0;
            std::vector<std::pair<std::size_t, std::size_t>> labelItems;
            std::size_t itemStart = cursor;
            while (cursor < tokens_.size()) {
                const auto& t = tokens_[cursor].text;
                if (t == "endcase" && nest == 0) break;
                if (t == "(" || t == "[" || t == "{") ++nest;
                else if (t == ")" || t == "]" || t == "}") --nest;
                else if (t == "?" && nest == 0) ++ternary;
                else if (t == "," && nest == 0 && ternary == 0) {
                    if (itemStart < cursor) labelItems.emplace_back(itemStart, cursor);
                    itemStart = cursor + 1;
                } else if (t == ":" && nest == 0) {
                    if (ternary > 0) --ternary;
                    else break;
                }
                ++cursor;
            }
            if (cursor >= tokens_.size() || tokens_[cursor].text == "endcase") break;
            if (itemStart < cursor) labelItems.emplace_back(itemStart, cursor);

            bool isDefaultArm = false;
            for (std::size_t k = labelBegin; k < cursor; ++k) {
                if (tokens_[k].text == "default") { hasDefault = true; isDefaultArm = true; }
            }
            ++cursor; // skip ':'
            cursor = skipAttributes(cursor);
            if (cursor >= tokens_.size() || tokens_[cursor].text == "endcase") break;

            // Build exact ConditionGuard and BranchStep for this case arm
            ConditionGuard armGuard = activeGuard;
            BranchStep step;
            if (isDefaultArm) {
                if (nonDefaultArmCount == 0) {
                    // Single-arm `case (sel) default: ... endcase` is unconditionally tautological!
                    step.provablyTautology = true;
                } else if (!anyPriorArmUnknown && !priorArmConds.empty()) {
                    std::shared_ptr<ExprNode> anyPrior = priorArmConds.front();
                    for (std::size_t pi = 1; pi < priorArmConds.size(); ++pi) {
                        anyPrior = makeBinaryNode("||", anyPrior, priorArmConds[pi]);
                    }
                    auto notAny = std::make_shared<ExprNode>();
                    notAny->kind = ExprKind::Unary;
                    notAny->op = "!";
                    notAny->width = 1;
                    notAny->sized = true;
                    notAny->lhs = anyPrior;

                    ConditionGuard defCond;
                    defCond.addClause(notAny);
                    ConditionGuard negDefCond;
                    negDefCond.addClause(anyPrior);

                    if (ConditionGuard::checkIntersection(activeGuard, defCond, false) == GuardRelation::Disjoint) {
                        armGuard.contradictory = true;
                    } else if (ConditionGuard::checkIntersection(activeGuard, negDefCond, false) == GuardRelation::Disjoint) {
                        step.provablyTautology = true;
                    }
                    armGuard.mergeFrom(defCond);
                    step.negatedCond = std::move(negDefCond);
                } else {
                    step.opaque = true;
                }
            } else {
                ++nonDefaultArmCount;
                std::shared_ptr<ExprNode> armDisj;
                bool armUnknown = isCaseWildcard || !selAst || exprContainsUnknown(selAst);
                if (!armUnknown) {
                    for (const auto& [ib, ie] : labelItems) {
                        auto lblAst = parseConditionAst(ib, ie, &state);
                        if (!lblAst || exprContainsUnknown(lblAst)) { armUnknown = true; break; }
                        auto eq = makeBinaryNode("==", selAst, lblAst);
                        armDisj = armDisj ? makeBinaryNode("||", armDisj, eq) : eq;
                    }
                }
                if (!armUnknown && armDisj) {
                    // Arm matches only if NOT matched by any prior arm AND matches this arm
                    std::shared_ptr<ExprNode> armEffective = armDisj;
                    if (!anyPriorArmUnknown && !priorArmConds.empty()) {
                        std::shared_ptr<ExprNode> anyPrior = priorArmConds.front();
                        for (std::size_t pi = 1; pi < priorArmConds.size(); ++pi) {
                            anyPrior = makeBinaryNode("||", anyPrior, priorArmConds[pi]);
                        }
                        auto notPrior = std::make_shared<ExprNode>();
                        notPrior->kind = ExprKind::Unary;
                        notPrior->op = "!";
                        notPrior->width = 1;
                        notPrior->sized = true;
                        notPrior->lhs = anyPrior;
                        armEffective = makeBinaryNode("&&", notPrior, armDisj);
                    }
                    ConditionGuard thisCond;
                    thisCond.addClause(armEffective);
                    auto negArm = std::make_shared<ExprNode>();
                    negArm->kind = ExprKind::Unary;
                    negArm->op = "!";
                    negArm->width = 1;
                    negArm->sized = true;
                    negArm->lhs = armEffective;
                    ConditionGuard negCond;
                    negCond.addClause(negArm);

                    if (ConditionGuard::checkIntersection(activeGuard, thisCond, false) == GuardRelation::Disjoint) {
                        armGuard.contradictory = true;
                    } else if (ConditionGuard::checkIntersection(activeGuard, negCond, false) == GuardRelation::Disjoint) {
                        step.provablyTautology = true;
                    }
                    armGuard.mergeFrom(thisCond);
                    step.negatedCond = std::move(negCond);
                    priorArmConds.push_back(armDisj);
                } else {
                    anyPriorArmUnknown = true;
                    step.opaque = true;
                    armGuard.hasUnknown = true;
                }
            }

            PathState branchState = state;
            auto outerWholes = extractWholeWrites(branchState.definite);
            if (!outerWholes.empty()) {
                branchState.enclosingDefaults.push_back({activeGuard, branchSteps.size(), std::move(outerWholes)});
            }
            auto armSteps = branchSteps;
            armSteps.push_back(std::move(step));

            const auto next = statement(cursor, branchState, armGuard, armSteps, depth + 1);
            branchDefinite.push_back(std::move(branchState.definite));
            const auto branchMod = PathState::diffBlockingVersions(state.blockingVersion, branchState.blockingVersion);
            allBranchBlockingMod.insert(branchMod.begin(), branchMod.end());
            if (next <= cursor || next >= tokens_.size()) return tokens_.size();
            cursor = next;
        }
        if (cursor >= tokens_.size() || tokens_[cursor].text != "endcase") return tokens_.size();
        if (hasDefault && !branchDefinite.empty()) {
            WriteMap common = branchDefinite.front();
            for (std::size_t i = 1; i < branchDefinite.size(); ++i) {
                common = intersectWriteMaps(common, branchDefinite[i]);
            }
            state.definite = unionWriteMaps(state.definite, common);
        }
        state.invalidateBlockingOpaque(allBranchBlockingMod);
        return cursor + 1;
    }

    [[nodiscard]] std::size_t statement(std::size_t begin, PathState& state,
                                        const ConditionGuard& activeGuard,
                                        const std::vector<BranchStep>& branchSteps, int depth) {
        begin = skipAttributes(begin);
        if (begin >= tokens_.size() || depth > 64) return tokens_.size();
        const auto& word = tokens_[begin].text;
        if (word == ";") return begin + 1;
        if ((word == "unique" || word == "unique0" || word == "priority") &&
            begin + 1 < tokens_.size() &&
            (tokens_[begin + 1].text == "if" || tokens_[begin + 1].text == "case" ||
             tokens_[begin + 1].text == "casex" || tokens_[begin + 1].text == "casez")) {
            return statement(begin + 1, state, activeGuard, branchSteps, depth + 1);
        }
        if (word == "begin") {
            auto i = begin + 1;
            if (i + 1 < tokens_.size() && tokens_[i].text == ":") i += 2;
            while (i < tokens_.size()) {
                i = skipAttributes(i);
                if (i >= tokens_.size() || tokens_[i].text == "end") break;
                const auto next = statement(i, state, activeGuard, branchSteps, depth + 1);
                if (next <= i || next == tokens_.size()) return tokens_.size();
                i = next;
            }
            if (i == tokens_.size()) return i;
            ++i;
            if (i + 1 < tokens_.size() && tokens_[i].text == ":") i += 2;
            return i;
        }
        if (word == "if") {
            if (begin + 1 >= tokens_.size()) return tokens_.size();
            const auto afterCondition = afterBalanced(begin + 1, "(", ")");
            if (afterCondition == tokens_.size()) return tokens_.size();

            auto condAst = parseConditionAst(begin + 2, afterCondition - 1, &state);
            const auto [condThen, condElse] = parseIfCondition(begin + 2, afterCondition - 1, &state);
            const std::string canonCond = canonicalConditionText(begin + 2, afterCondition - 1);

            ConditionGuard thenGuard = activeGuard;
            thenGuard.mergeFrom(condThen);
            if (!thenGuard.contradictory && !condThen.hasUnknown &&
                ConditionGuard::checkIntersection(activeGuard, condThen, false) == GuardRelation::Disjoint) {
                thenGuard.contradictory = true;
            }

            BranchStep thenStep;
            thenStep.canonicalText = canonCond;
            if (condElse) {
                if (ConditionGuard::checkIntersection(activeGuard, *condElse, false) == GuardRelation::Disjoint) {
                    thenStep.provablyTautology = true;
                }
                thenStep.negatedCond = *condElse;
            } else {
                thenStep.opaque = true;
                for (const auto& prevStep : branchSteps) {
                    if (!prevStep.canonicalText.empty() && prevStep.canonicalText == canonCond) {
                        thenStep.provablyTautology = true;
                        break;
                    }
                }
            }

            const WriteMap preDefinite = state.definite;
            const std::size_t preGuardedSize = state.guarded.size();
            const PathState preState = state;
            PathState thenState = state;
            auto thenOuterWholes = extractWholeWrites(thenState.definite);
            if (!thenOuterWholes.empty()) {
                thenState.enclosingDefaults.push_back({activeGuard, branchSteps.size(), std::move(thenOuterWholes)});
            }
            auto thenSteps = branchSteps;
            thenSteps.push_back(thenStep);
            const auto afterThen = statement(afterCondition, thenState, thenGuard, thenSteps, depth + 1);
            if (afterThen == tokens_.size()) return afterThen;

            auto mergeBlockingPhi = [&](const PathState& tState, const PathState& eState,
                                        const std::set<std::string>& modSigs) {
                for (const auto& s : modSigs) {
                    const std::size_t maxV = std::max(
                        tState.blockingVersion.contains(s) ? tState.blockingVersion.at(s) : 0,
                        eState.blockingVersion.contains(s) ? eState.blockingVersion.at(s) : 0);
                    state.blockingVersion[s] = maxV + 1;
                    const std::string joinKey = s + "@" + std::to_string(maxV + 1);

                    // Build deterministic phi `condAst ? thenVal : elseVal` when both branch values are known!
                    const bool thenModified = tState.blockingVersion.contains(s) &&
                        (!preState.blockingVersion.contains(s) || tState.blockingVersion.at(s) > preState.blockingVersion.at(s));
                    const bool elseModified = eState.blockingVersion.contains(s) &&
                        (!preState.blockingVersion.contains(s) || eState.blockingVersion.at(s) > preState.blockingVersion.at(s));
                    const bool thenKnown = !thenModified || tState.blockingBindings.contains(tState.currentVersionKey(s));
                    const bool elseKnown = !elseModified || eState.blockingBindings.contains(eState.currentVersionKey(s));

                    if (condAst && !exprContainsUnknown(condAst) && thenKnown && elseKnown) {
                        auto phi = std::make_shared<ExprNode>();
                        phi->kind = ExprKind::Ternary;
                        phi->cond = condAst;
                        phi->lhs = signalExprInState(s, tState);
                        phi->rhs = signalExprInState(s, eState);
                        phi->width = std::max(selfWidth(phi->lhs), selfWidth(phi->rhs));
                        phi->isSigned = exprIsSigned(phi->lhs) && exprIsSigned(phi->rhs);
                        phi->sized = true;

                        auto cast = std::make_shared<ExprNode>();
                        cast->kind = ExprKind::AssignCast;
                        cast->lhs = std::move(phi);
                        SignalType st{1, false, 0, 0, true};
                        if (currentModuleScope_) {
                            if (const auto tit = currentModuleScope_->signalTypes.find(s);
                                tit != currentModuleScope_->signalTypes.end()) {
                                st = tit->second;
                            }
                        }
                        cast->width = std::max(1, st.width);
                        cast->isSigned = st.isSigned;
                        cast->sized = true;
                        state.blockingBindings[joinKey] = std::move(cast);
                    } else {
                        state.blockingBindings.erase(joinKey);
                    }
                }
            };

            const auto afterThenSkip = skipAttributes(afterThen);
            if (afterThenSkip < tokens_.size() && tokens_[afterThenSkip].text == "else") {
                ConditionGuard elseGuard = activeGuard;
                if (condElse) {
                    elseGuard.mergeFrom(*condElse);
                    if (!elseGuard.contradictory &&
                        ConditionGuard::checkIntersection(activeGuard, *condElse, false) == GuardRelation::Disjoint) {
                        elseGuard.contradictory = true;
                    }
                }
                BranchStep elseStep;
                if (!condThen.hasUnknown) {
                    if (ConditionGuard::checkIntersection(activeGuard, condThen, false) == GuardRelation::Disjoint) {
                        elseStep.provablyTautology = true;
                    }
                    elseStep.negatedCond = condThen;
                } else {
                    elseStep.opaque = true;
                }

                PathState elseState = preState;
                auto elseOuterWholes = extractWholeWrites(elseState.definite);
                if (!elseOuterWholes.empty()) {
                    elseState.enclosingDefaults.push_back({activeGuard, branchSteps.size(), std::move(elseOuterWholes)});
                }
                auto elseSteps = branchSteps;
                elseSteps.push_back(std::move(elseStep));
                const auto afterElse = statement(afterThenSkip + 1, elseState, elseGuard, elseSteps, depth + 1);
                if (afterElse == tokens_.size()) return afterElse;

                const WriteMap branchCommon = intersectWriteMaps(thenState.definite, elseState.definite);
                state.definite = unionWriteMaps(preDefinite, branchCommon);
                auto newlyBlockMod = PathState::diffBlockingVersions(preState.blockingVersion, thenState.blockingVersion);
                const auto elseMod = PathState::diffBlockingVersions(preState.blockingVersion, elseState.blockingVersion);
                newlyBlockMod.insert(elseMod.begin(), elseMod.end());
                mergeBlockingPhi(thenState, elseState, newlyBlockMod);

                if (!thenGuard.contradictory && !thenGuard.hasUnknown && !thenGuard.clauses.empty()) {
                    auto delta = subtractWriteMaps(thenState.definite, branchCommon);
                    if (!delta.empty()) state.guarded.push_back({thenGuard, std::move(delta)});
                }
                if (condElse && !elseGuard.contradictory && !elseGuard.hasUnknown && !elseGuard.clauses.empty()) {
                    auto delta = subtractWriteMaps(elseState.definite, branchCommon);
                    if (!delta.empty()) state.guarded.push_back({elseGuard, std::move(delta)});
                }
                for (std::size_t gi = preGuardedSize; gi < thenState.guarded.size(); ++gi) {
                    state.guarded.push_back(thenState.guarded[gi]);
                }
                for (std::size_t gi = preGuardedSize; gi < elseState.guarded.size(); ++gi) {
                    state.guarded.push_back(elseState.guarded[gi]);
                }
                return afterElse;
            }

            // Without `else`: merge blocking phi (`cond ? thenState : preState`) & propagate guarded writes!
            const auto newlyBlockMod = PathState::diffBlockingVersions(preState.blockingVersion, thenState.blockingVersion);
            mergeBlockingPhi(thenState, preState, newlyBlockMod);
            if (!thenGuard.contradictory && !thenGuard.hasUnknown && !thenGuard.clauses.empty()) {
                WriteMap preNonWhole = preDefinite;
                clearWholeWrites(preNonWhole);
                auto delta = subtractWriteMaps(thenState.definite, preNonWhole);
                if (!delta.empty()) state.guarded.push_back({thenGuard, std::move(delta)});
            }
            for (std::size_t gi = preGuardedSize; gi < thenState.guarded.size(); ++gi) {
                state.guarded.push_back(thenState.guarded[gi]);
            }
            return afterThen;
        }
        if (word == "case" || word == "casex" || word == "casez") {
            return parseCase(begin, state, activeGuard, branchSteps, depth + 1);
        }
        if (word == "for" || word == "while" || word == "repeat") {
            if (begin + 1 >= tokens_.size()) return tokens_.size();
            const auto afterHeader = afterBalanced(begin + 1, "(", ")");
            if (afterHeader == tokens_.size()) return tokens_.size();
            PathState loopState = state;
            std::set<std::string> headerMod;
            for (std::size_t h = begin + 2; h + 1 < afterHeader - 1; ++h) {
                if (tokens_[h].kind == parser::HdlTokenKind::Identifier &&
                    (tokens_[h + 1].text == "=" || tokens_[h + 1].text == "++" ||
                     tokens_[h + 1].text == "--" || tokens_[h + 1].text == "+=" ||
                     tokens_[h + 1].text == "-=")) {
                    headerMod.insert(tokens_[h].text);
                }
            }
            loopState.invalidateBlockingOpaque(headerMod);
            const auto afterBody = statement(afterHeader, loopState, activeGuard, branchSteps, depth + 1);
            std::set<std::string> newlyMod = headerMod;
            const auto bodyMod = PathState::diffBlockingVersions(state.blockingVersion, loopState.blockingVersion);
            newlyMod.insert(bodyMod.begin(), bodyMod.end());
            state.invalidateBlockingOpaque(newlyMod);
            return afterBody;
        }
        if (word == "forever") {
            PathState loopState = state;
            return statement(begin + 1, loopState, activeGuard, branchSteps, depth + 1);
        }
        if (word == "@" && begin + 1 < tokens_.size()) {
            std::size_t next = begin + 1;
            if (tokens_[next].text == "(") next = afterBalanced(next, "(", ")");
            else ++next;
            return statement(next, state, activeGuard, branchSteps, depth + 1);
        }
        if (word == "#" && begin + 1 < tokens_.size()) {
            std::size_t next = begin + 1;
            if (tokens_[next].text == "(") next = afterBalanced(next, "(", ")");
            else ++next;
            return statement(next, state, activeGuard, branchSteps, depth + 1);
        }
        if (word == "fork") return tokens_.size();

        std::size_t assignment = tokens_.size();
        bool isBlockingAssign = false;
        int parens = 0, brackets = 0, braces = 0;
        for (auto i = begin; i < tokens_.size(); ++i) {
            const auto& value = tokens_[i].text;
            if (value == "(") ++parens;
            else if (value == ")") --parens;
            else if (value == "[") ++brackets;
            else if (value == "]") --brackets;
            else if (value == "{") ++braces;
            else if (value == "}") --braces;
            if (parens < 0 || brackets < 0 || braces < 0) return tokens_.size();
            if (parens || brackets || braces) continue;
            if (assignment == tokens_.size() && (value == "=" || value == "<=")) {
                assignment = i;
                isBlockingAssign = (value == "=");
            }
            if (value == ";") {
                if (assignment < i) {
                    std::vector<LValueTarget> lhsTargets;
                    if (collectLValueTargets(begin, assignment, lhsTargets, 0, &state) && !lhsTargets.empty()) {
                        bool anyOverlap = false;
                        WriteMap localAdded;
                        std::set<std::string> writtenSignals;
                        const ConditionGuard emptyGuard;
                        for (const auto& t : lhsTargets) {
                            writtenSignals.insert(t.signal);
                            if (targetOverlapsWriteMap(t, state.definite, emptyGuard, activeGuard, true)) {
                                anyOverlap = true;
                            }
                            if (!anyOverlap && !activeGuard.contradictory) {
                                for (const auto& enc : state.enclosingDefaults) {
                                    if (!isStrictlyOptionalOverride(enc, branchSteps) &&
                                        targetOverlapsWriteMap(t, enc.writes, enc.guard, activeGuard, false)) {
                                        anyOverlap = true;
                                        break;
                                    }
                                }
                            }
                            if (!anyOverlap && !activeGuard.contradictory) {
                                for (const auto& gw : state.guarded) {
                                    if (targetOverlapsWriteMap(t, gw.writes, gw.guard, activeGuard, false)) {
                                        anyOverlap = true;
                                        break;
                                    }
                                }
                            }
                            if (!anyOverlap && targetOverlapsWriteMap(t, localAdded, emptyGuard, activeGuard, true)) {
                                anyOverlap = true;
                            }
                            recordTargetIntoWriteMap(t, localAdded);
                        }
                        if (anyOverlap) found_.push_back(begin);

                        // Update blocking SSA version/binding ONLY for blocking `=` (NEVER for NBA `<=`!)
                        if (isBlockingAssign) {
                            if (lhsTargets.size() == 1 && lhsTargets.front().whole) {
                                const std::string& sig = lhsTargets.front().signal;
                                auto rhsAst = parseConditionAst(assignment + 1, i, &state);
                                std::shared_ptr<ExprNode> rhsCast;
                                if (rhsAst && !exprContainsUnknown(rhsAst)) {
                                    rhsCast = std::make_shared<ExprNode>();
                                    rhsCast->kind = ExprKind::AssignCast;
                                    rhsCast->lhs = std::move(rhsAst);
                                    SignalType st{1, false, 0, 0, true};
                                    if (currentModuleScope_) {
                                        if (const auto tit = currentModuleScope_->signalTypes.find(sig);
                                            tit != currentModuleScope_->signalTypes.end()) {
                                            st = tit->second;
                                        }
                                    }
                                    rhsCast->width = std::max(1, st.width);
                                    rhsCast->isSigned = st.isSigned;
                                    rhsCast->sized = true;
                                }
                                state.recordBlockingAssignment(sig, rhsCast);
                            } else {
                                state.invalidateBlockingOpaque(writtenSignals);
                            }
                        }
                        for (const auto& t : lhsTargets) {
                            recordTargetIntoWriteMap(t, state.definite);
                        }
                    }
                }
                return i + 1;
            }
            if (value == "end" || value == "else" || value == "endcase")
                return tokens_.size();
        }
        return tokens_.size();
    }
};

} // namespace fpga::analysis::detail
