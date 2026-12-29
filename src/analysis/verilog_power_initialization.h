#pragma once
#include "analysis/power_on_policy.h"
#include "parser/design_parser.h"
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace fpga::analysis {

namespace detail {

struct ConstEvalValue {
    std::int64_t value{0};
    std::size_t width{32};
    bool isSigned{true};
};

struct PureConstFunction {
    std::string name;
    std::vector<std::string> params;
    std::size_t exprBegin{0};
    std::size_t exprEnd{0};
};

class VerilogConstEvaluator {
public:
    VerilogConstEvaluator(const std::vector<parser::HdlToken>& tokens,
                          const std::map<std::string, ConstEvalValue>& params,
                          const std::map<std::string, std::size_t>& signalWidths,
                          const std::map<std::string, PureConstFunction>& funcs)
        : tokens_(tokens), params_(params), signalWidths_(signalWidths), funcs_(funcs) {}

    [[nodiscard]] std::optional<ConstEvalValue> eval(
        std::size_t begin, std::size_t end,
        const std::map<std::string, ConstEvalValue>* locals = nullptr,
        int depth = 0) const {
        if (begin >= end || depth > 24) return std::nullopt;
        std::size_t pos = begin;
        auto val = parseTernary(pos, end, locals, depth + 1);
        if (!val || pos != end) return std::nullopt;
        return val;
    }

    static std::optional<ConstEvalValue> parseLiteral(const std::string& raw) {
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
                if (idx == s.size()) return ConstEvalValue{v, 32, true};
            } catch (...) {}
            return std::nullopt;
        }
        std::size_t width = 32;
        if (tick > 0) {
            try {
                std::size_t idx = 0;
                const auto w = std::stoull(s.substr(0, tick), &idx, 10);
                if (idx != tick || w == 0 || w > 1024) return std::nullopt;
                width = static_cast<std::size_t>(w);
            } catch (...) { return std::nullopt; }
        }
        std::size_t p = tick + 1;
        if (p >= s.size()) return std::nullopt;
        // SystemVerilog unsized fill literals '0, '1 (reject 'x, 'z)
        if (tick == 0 && s.size() == 2) {
            if (s[1] == '0') return ConstEvalValue{0, 1, false};
            if (s[1] == '1') return ConstEvalValue{-1, 1, false};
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
            const auto uv = std::stoull(digits, &idx, base);
            if (idx != digits.size()) return std::nullopt;
            std::uint64_t masked = uv;
            if (width < 64) masked &= ((std::uint64_t{1} << width) - 1);
            std::int64_t signedVal = static_cast<std::int64_t>(masked);
            if (isSigned && width < 64 && width > 0 &&
                (masked & (std::uint64_t{1} << (width - 1))) != 0) {
                signedVal = static_cast<std::int64_t>(masked | (~((std::uint64_t{1} << width) - 1)));
            }
            return ConstEvalValue{signedVal, width, isSigned};
        } catch (...) {}
        return std::nullopt;
    }

private:
    const std::vector<parser::HdlToken>& tokens_;
    const std::map<std::string, ConstEvalValue>& params_;
    const std::map<std::string, std::size_t>& signalWidths_;
    const std::map<std::string, PureConstFunction>& funcs_;

    static std::int64_t clog2Value(std::int64_t n) {
        if (n <= 1) return 0;
        std::uint64_t v = static_cast<std::uint64_t>(n - 1);
        std::int64_t bits = 0;
        while (v > 0) { ++bits; v >>= 1; }
        return bits;
    }

    std::optional<ConstEvalValue> parseTernary(
        std::size_t& pos, std::size_t end,
        const std::map<std::string, ConstEvalValue>* locals, int depth) const {
        auto cond = parseLogicalOr(pos, end, locals, depth + 1);
        if (!cond) return std::nullopt;
        if (pos < end && tokens_[pos].text == "?") {
            ++pos;
            auto tVal = parseTernary(pos, end, locals, depth + 1);
            if (!tVal || pos >= end || tokens_[pos].text != ":") return std::nullopt;
            ++pos;
            auto fVal = parseTernary(pos, end, locals, depth + 1);
            if (!fVal) return std::nullopt;
            const std::size_t w = std::max(tVal->width, fVal->width);
            const bool sg = tVal->isSigned && fVal->isSigned;
            return ConstEvalValue{cond->value != 0 ? tVal->value : fVal->value, w, sg};
        }
        return cond;
    }

    std::optional<ConstEvalValue> parseLogicalOr(
        std::size_t& pos, std::size_t end,
        const std::map<std::string, ConstEvalValue>* locals, int depth) const {
        auto lhs = parseLogicalAnd(pos, end, locals, depth + 1);
        if (!lhs) return std::nullopt;
        while (pos < end && (tokens_[pos].text == "||" ||
               (tokens_[pos].text == "|" && pos + 1 < end && tokens_[pos + 1].text == "|"))) {
            pos += (tokens_[pos].text == "||") ? 1 : 2;
            auto rhs = parseLogicalAnd(pos, end, locals, depth + 1);
            if (!rhs) return std::nullopt;
            lhs = ConstEvalValue{(lhs->value != 0 || rhs->value != 0) ? 1 : 0, 1, false};
        }
        return lhs;
    }

    std::optional<ConstEvalValue> parseLogicalAnd(
        std::size_t& pos, std::size_t end,
        const std::map<std::string, ConstEvalValue>* locals, int depth) const {
        auto lhs = parseBitOr(pos, end, locals, depth + 1);
        if (!lhs) return std::nullopt;
        while (pos < end && (tokens_[pos].text == "&&" ||
               (tokens_[pos].text == "&" && pos + 1 < end && tokens_[pos + 1].text == "&"))) {
            pos += (tokens_[pos].text == "&&") ? 1 : 2;
            auto rhs = parseBitOr(pos, end, locals, depth + 1);
            if (!rhs) return std::nullopt;
            lhs = ConstEvalValue{(lhs->value != 0 && rhs->value != 0) ? 1 : 0, 1, false};
        }
        return lhs;
    }

    std::optional<ConstEvalValue> parseBitOr(
        std::size_t& pos, std::size_t end,
        const std::map<std::string, ConstEvalValue>* locals, int depth) const {
        auto lhs = parseBitXor(pos, end, locals, depth + 1);
        if (!lhs) return std::nullopt;
        while (pos < end && tokens_[pos].text == "|" &&
               !(pos + 1 < end && tokens_[pos + 1].text == "|")) {
            ++pos;
            auto rhs = parseBitXor(pos, end, locals, depth + 1);
            if (!rhs) return std::nullopt;
            lhs = ConstEvalValue{lhs->value | rhs->value,
                                 std::max(lhs->width, rhs->width),
                                 lhs->isSigned && rhs->isSigned};
        }
        return lhs;
    }

    std::optional<ConstEvalValue> parseBitXor(
        std::size_t& pos, std::size_t end,
        const std::map<std::string, ConstEvalValue>* locals, int depth) const {
        auto lhs = parseBitAnd(pos, end, locals, depth + 1);
        if (!lhs) return std::nullopt;
        while (pos < end && (tokens_[pos].text == "^" || tokens_[pos].text == "^~" ||
                             tokens_[pos].text == "~^")) {
            const bool xnor = (tokens_[pos].text != "^");
            ++pos;
            auto rhs = parseBitAnd(pos, end, locals, depth + 1);
            if (!rhs) return std::nullopt;
            const auto v = xnor ? ~(lhs->value ^ rhs->value) : (lhs->value ^ rhs->value);
            lhs = ConstEvalValue{v, std::max(lhs->width, rhs->width),
                                 lhs->isSigned && rhs->isSigned};
        }
        return lhs;
    }

    std::optional<ConstEvalValue> parseBitAnd(
        std::size_t& pos, std::size_t end,
        const std::map<std::string, ConstEvalValue>* locals, int depth) const {
        auto lhs = parseEquality(pos, end, locals, depth + 1);
        if (!lhs) return std::nullopt;
        while (pos < end && tokens_[pos].text == "&" &&
               !(pos + 1 < end && tokens_[pos + 1].text == "&")) {
            ++pos;
            auto rhs = parseEquality(pos, end, locals, depth + 1);
            if (!rhs) return std::nullopt;
            lhs = ConstEvalValue{lhs->value & rhs->value,
                                 std::max(lhs->width, rhs->width),
                                 lhs->isSigned && rhs->isSigned};
        }
        return lhs;
    }

    std::optional<ConstEvalValue> parseEquality(
        std::size_t& pos, std::size_t end,
        const std::map<std::string, ConstEvalValue>* locals, int depth) const {
        auto lhs = parseRelational(pos, end, locals, depth + 1);
        if (!lhs) return std::nullopt;
        while (pos < end) {
            bool isEq = false, isNeq = false;
            std::size_t step = 0;
            const auto& t = tokens_[pos].text;
            if (t == "==" || t == "===") { isEq = true; step = 1; }
            else if (t == "!=" || t == "!==") { isNeq = true; step = 1; }
            else if (t == "=" && pos + 1 < end && tokens_[pos + 1].text == "=") {
                isEq = true; step = (pos + 2 < end && tokens_[pos + 2].text == "=") ? 3 : 2;
            } else if (t == "!" && pos + 1 < end && tokens_[pos + 1].text == "=") {
                isNeq = true; step = (pos + 2 < end && tokens_[pos + 2].text == "=") ? 3 : 2;
            }
            if (!isEq && !isNeq) break;
            pos += step;
            auto rhs = parseRelational(pos, end, locals, depth + 1);
            if (!rhs) return std::nullopt;
            const bool eq = lhs->value == rhs->value;
            lhs = ConstEvalValue{(isEq ? eq : !eq) ? 1 : 0, 1, false};
        }
        return lhs;
    }

    std::optional<ConstEvalValue> parseRelational(
        std::size_t& pos, std::size_t end,
        const std::map<std::string, ConstEvalValue>* locals, int depth) const {
        auto lhs = parseShift(pos, end, locals, depth + 1);
        if (!lhs) return std::nullopt;
        while (pos < end) {
            const auto& t = tokens_[pos].text;
            int op = 0; // 1:<, 2:<=, 3:>, 4:>=
            std::size_t step = 0;
            if (t == "<=" ) { op = 2; step = 1; }
            else if (t == ">=") { op = 4; step = 1; }
            else if (t == "<" && !(pos + 1 < end && tokens_[pos + 1].text == "<")) {
                if (pos + 1 < end && tokens_[pos + 1].text == "=") { op = 2; step = 2; }
                else { op = 1; step = 1; }
            } else if (t == ">" && !(pos + 1 < end && tokens_[pos + 1].text == ">")) {
                if (pos + 1 < end && tokens_[pos + 1].text == "=") { op = 4; step = 2; }
                else { op = 3; step = 1; }
            }
            if (op == 0) break;
            pos += step;
            auto rhs = parseShift(pos, end, locals, depth + 1);
            if (!rhs) return std::nullopt;
            bool res = false;
            if (op == 1) res = lhs->value < rhs->value;
            else if (op == 2) res = lhs->value <= rhs->value;
            else if (op == 3) res = lhs->value > rhs->value;
            else res = lhs->value >= rhs->value;
            lhs = ConstEvalValue{res ? 1 : 0, 1, false};
        }
        return lhs;
    }

    std::optional<ConstEvalValue> parseShift(
        std::size_t& pos, std::size_t end,
        const std::map<std::string, ConstEvalValue>* locals, int depth) const {
        auto lhs = parseAdditive(pos, end, locals, depth + 1);
        if (!lhs) return std::nullopt;
        while (pos < end) {
            const auto& t = tokens_[pos].text;
            int kind = 0; // 1:<<, 2:>>, 3:>>>
            std::size_t step = 0;
            if (t == "<<<" || t == "<<") { kind = 1; step = 1; }
            else if (t == ">>>") { kind = 3; step = 1; }
            else if (t == ">>") { kind = 2; step = 1; }
            else if (t == "<" && pos + 1 < end && tokens_[pos + 1].text == "<") {
                kind = 1; step = (pos + 2 < end && tokens_[pos + 2].text == "<") ? 3 : 2;
            } else if (t == ">" && pos + 1 < end && tokens_[pos + 1].text == ">") {
                if (pos + 2 < end && tokens_[pos + 2].text == ">") { kind = 3; step = 3; }
                else { kind = 2; step = 2; }
            }
            if (kind == 0) break;
            pos += step;
            auto rhs = parseAdditive(pos, end, locals, depth + 1);
            if (!rhs || rhs->value < 0) return std::nullopt;
            std::int64_t out = 0;
            if (rhs->value < 63) {
                const unsigned sh = static_cast<unsigned>(rhs->value);
                if (kind == 1) out = static_cast<std::int64_t>(static_cast<std::uint64_t>(lhs->value) << sh);
                else if (kind == 2) out = static_cast<std::int64_t>(static_cast<std::uint64_t>(lhs->value) >> sh);
                else out = lhs->value >> sh;
            }
            lhs = ConstEvalValue{out, lhs->width, lhs->isSigned};
        }
        return lhs;
    }

    std::optional<ConstEvalValue> parseAdditive(
        std::size_t& pos, std::size_t end,
        const std::map<std::string, ConstEvalValue>* locals, int depth) const {
        auto lhs = parseMultiplicative(pos, end, locals, depth + 1);
        if (!lhs) return std::nullopt;
        while (pos < end && (tokens_[pos].text == "+" || tokens_[pos].text == "-")) {
            const bool add = tokens_[pos].text == "+";
            ++pos;
            auto rhs = parseMultiplicative(pos, end, locals, depth + 1);
            if (!rhs) return std::nullopt;
            lhs = ConstEvalValue{add ? (lhs->value + rhs->value) : (lhs->value - rhs->value),
                                 std::max(lhs->width, rhs->width),
                                 lhs->isSigned && rhs->isSigned};
        }
        return lhs;
    }

    std::optional<ConstEvalValue> parseMultiplicative(
        std::size_t& pos, std::size_t end,
        const std::map<std::string, ConstEvalValue>* locals, int depth) const {
        auto lhs = parsePower(pos, end, locals, depth + 1);
        if (!lhs) return std::nullopt;
        while (pos < end && (tokens_[pos].text == "*" || tokens_[pos].text == "/" ||
                             tokens_[pos].text == "%")) {
            const auto op = tokens_[pos].text;
            ++pos;
            auto rhs = parsePower(pos, end, locals, depth + 1);
            if (!rhs) return std::nullopt;
            if ((op == "/" || op == "%") && rhs->value == 0) return std::nullopt;
            std::int64_t v = 0;
            if (op == "*") v = lhs->value * rhs->value;
            else if (op == "/") v = lhs->value / rhs->value;
            else v = lhs->value % rhs->value;
            lhs = ConstEvalValue{v, std::max(lhs->width, rhs->width),
                                 lhs->isSigned && rhs->isSigned};
        }
        return lhs;
    }

    std::optional<ConstEvalValue> parsePower(
        std::size_t& pos, std::size_t end,
        const std::map<std::string, ConstEvalValue>* locals, int depth) const {
        auto lhs = parseUnary(pos, end, locals, depth + 1);
        if (!lhs) return std::nullopt;
        if (pos < end && (tokens_[pos].text == "**" ||
            (tokens_[pos].text == "*" && pos + 1 < end && tokens_[pos + 1].text == "*"))) {
            pos += (tokens_[pos].text == "**") ? 1 : 2;
            auto rhs = parsePower(pos, end, locals, depth + 1);
            if (!rhs) return std::nullopt;
            if (rhs->value < 0) return ConstEvalValue{0, lhs->width, lhs->isSigned};
            if (rhs->value > 62) return std::nullopt;
            std::int64_t acc = 1;
            for (std::int64_t i = 0; i < rhs->value; ++i) acc *= lhs->value;
            return ConstEvalValue{acc, lhs->width, lhs->isSigned};
        }
        return lhs;
    }

    std::optional<ConstEvalValue> parseUnary(
        std::size_t& pos, std::size_t end,
        const std::map<std::string, ConstEvalValue>* locals, int depth) const {
        if (pos >= end) return std::nullopt;
        const auto& t = tokens_[pos].text;
        // Two-token unary reduction: `~|` / `~&` / `~^` / `^~`
        if (pos + 1 < end &&
            ((t == "~" && (tokens_[pos + 1].text == "|" || tokens_[pos + 1].text == "&" || tokens_[pos + 1].text == "^")) ||
             (t == "^" && tokens_[pos + 1].text == "~"))) {
            const std::string comb = t + tokens_[pos + 1].text;
            pos += 2;
            auto v = parseUnary(pos, end, locals, depth + 1);
            if (!v) return std::nullopt;
            const std::uint64_t mask = (v->width >= 64) ? ~std::uint64_t{0}
                                                        : ((std::uint64_t{1} << v->width) - 1);
            const std::uint64_t bits = static_cast<std::uint64_t>(v->value) & mask;
            if (comb == "~&") return ConstEvalValue{(bits != mask) ? 1 : 0, 1, false};
            if (comb == "~|") return ConstEvalValue{(bits == 0) ? 1 : 0, 1, false};
            int parity = 0;
            for (std::uint64_t x = bits; x != 0; x &= (x - 1)) parity ^= 1;
            return ConstEvalValue{parity ^ 1, 1, false};
        }
        if (t == "+" || t == "-" || t == "~" || t == "!" || t == "&" || t == "|" || t == "^" ||
            t == "~&" || t == "~|" || t == "~^" || t == "^~") {
            ++pos;
            auto v = parseUnary(pos, end, locals, depth + 1);
            if (!v) return std::nullopt;
            if (t == "+") return v;
            if (t == "-") return ConstEvalValue{-v->value, v->width, true};
            if (t == "~") return ConstEvalValue{~v->value, v->width, v->isSigned};
            if (t == "!") return ConstEvalValue{v->value == 0 ? 1 : 0, 1, false};
            const std::uint64_t mask = (v->width >= 64) ? ~std::uint64_t{0}
                                                        : ((std::uint64_t{1} << v->width) - 1);
            const std::uint64_t bits = static_cast<std::uint64_t>(v->value) & mask;
            if (t == "&") return ConstEvalValue{(bits == mask) ? 1 : 0, 1, false};
            if (t == "~&") return ConstEvalValue{(bits != mask) ? 1 : 0, 1, false};
            if (t == "|") return ConstEvalValue{(bits != 0) ? 1 : 0, 1, false};
            if (t == "~|") return ConstEvalValue{(bits == 0) ? 1 : 0, 1, false};
            int parity = 0;
            for (std::uint64_t x = bits; x != 0; x &= (x - 1)) parity ^= 1;
            return ConstEvalValue{(t == "^") ? parity : (parity ^ 1), 1, false};
        }
        return parsePrimary(pos, end, locals, depth + 1);
    }

    std::optional<ConstEvalValue> parsePrimary(
        std::size_t& pos, std::size_t end,
        const std::map<std::string, ConstEvalValue>* locals, int depth) const {
        if (pos >= end || depth > 48) return std::nullopt;
        const auto& tok = tokens_[pos];
        if (tok.text == "(") {
            ++pos;
            auto v = parseTernary(pos, end, locals, depth + 1);
            if (!v || pos >= end || tokens_[pos].text != ")") return std::nullopt;
            ++pos;
            return v;
        }
        if (tok.text == "{") {
            ++pos;
            // Check replication {N{expr}} vs concatenation {e1, e2, ...}
            auto first = parseTernary(pos, end, locals, depth + 1);
            if (!first) return std::nullopt;
            if (pos < end && tokens_[pos].text == "{") {
                // Replication
                if (first->value <= 0 || first->value > 1024) return std::nullopt;
                ++pos;
                std::vector<ConstEvalValue> inner;
                while (pos < end) {
                    auto item = parseTernary(pos, end, locals, depth + 1);
                    if (!item) return std::nullopt;
                    inner.push_back(*item);
                    if (pos < end && tokens_[pos].text == ",") { ++pos; continue; }
                    break;
                }
                if (pos >= end || tokens_[pos].text != "}") return std::nullopt;
                ++pos;
                if (pos >= end || tokens_[pos].text != "}") return std::nullopt;
                ++pos;
                std::uint64_t chunkVal = 0;
                std::size_t chunkW = 0;
                for (const auto& iv : inner) {
                    const std::size_t w = std::min<std::size_t>(iv.width, 64);
                    const std::uint64_t m = (w >= 64) ? ~std::uint64_t{0} : ((std::uint64_t{1} << w) - 1);
                    if (w < 64) chunkVal = (chunkVal << w) | (static_cast<std::uint64_t>(iv.value) & m);
                    else chunkVal = static_cast<std::uint64_t>(iv.value);
                    chunkW += iv.width;
                }
                std::uint64_t totalVal = 0;
                std::size_t totalW = chunkW * static_cast<std::size_t>(first->value);
                for (std::int64_t r = 0; r < first->value; ++r) {
                    if (chunkW < 64) totalVal = (totalVal << chunkW) | chunkVal;
                    else totalVal = chunkVal;
                }
                return ConstEvalValue{static_cast<std::int64_t>(totalVal), totalW, false};
            }
            // Concatenation
            std::vector<ConstEvalValue> items{*first};
            while (pos < end && tokens_[pos].text == ",") {
                ++pos;
                auto item = parseTernary(pos, end, locals, depth + 1);
                if (!item) return std::nullopt;
                items.push_back(*item);
            }
            if (pos >= end || tokens_[pos].text != "}") return std::nullopt;
            ++pos;
            std::uint64_t acc = 0;
            std::size_t totalW = 0;
            for (const auto& iv : items) {
                const std::size_t w = std::min<std::size_t>(iv.width, 64);
                const std::uint64_t m = (w >= 64) ? ~std::uint64_t{0} : ((std::uint64_t{1} << w) - 1);
                if (w < 64) acc = (acc << w) | (static_cast<std::uint64_t>(iv.value) & m);
                else acc = static_cast<std::uint64_t>(iv.value);
                totalW += iv.width;
            }
            return ConstEvalValue{static_cast<std::int64_t>(acc), totalW, false};
        }
        if (tok.kind == parser::HdlTokenKind::Number) {
            ++pos;
            return parseLiteral(tok.text);
        }
        if (tok.kind == parser::HdlTokenKind::String) {
            ++pos;
            const std::size_t charCount = tok.text.size() >= 2 ? tok.text.size() - 2 : 0;
            std::uint64_t acc = 0;
            for (std::size_t i = 1; i + 1 < tok.text.size(); ++i) {
                acc = (acc << 8) | static_cast<unsigned char>(tok.text[i]);
            }
            return ConstEvalValue{static_cast<std::int64_t>(acc), std::max<std::size_t>(8, charCount * 8), false};
        }
        if (tok.kind == parser::HdlTokenKind::Identifier) {
            const std::string name = tok.text;
            ++pos;
            // System or user constant function call
            if (pos < end && tokens_[pos].text == "(") {
                ++pos;
                if (name == "$bits") {
                    // Special case: $bits(signal_or_expr)
                    std::size_t argStart = pos;
                    int d = 1;
                    while (pos < end && d > 0) {
                        if (tokens_[pos].text == "(") ++d;
                        else if (tokens_[pos].text == ")") --d;
                        if (d > 0) ++pos;
                    }
                    if (d != 0 || pos >= end) return std::nullopt;
                    const std::size_t argEnd = pos;
                    ++pos;
                    if (argStart + 1 == argEnd &&
                        tokens_[argStart].kind == parser::HdlTokenKind::Identifier) {
                        const auto sit = signalWidths_.find(tokens_[argStart].text);
                        if (sit != signalWidths_.end()) {
                            return ConstEvalValue{static_cast<std::int64_t>(sit->second), 32, true};
                        }
                    }
                    const auto ev = eval(argStart, argEnd, locals, depth + 1);
                    if (!ev) return std::nullopt;
                    return ConstEvalValue{static_cast<std::int64_t>(ev->width), 32, true};
                }
                std::vector<ConstEvalValue> args;
                if (pos < end && tokens_[pos].text != ")") {
                    while (pos < end) {
                        auto a = parseTernary(pos, end, locals, depth + 1);
                        if (!a) return std::nullopt;
                        args.push_back(*a);
                        if (pos < end && tokens_[pos].text == ",") { ++pos; continue; }
                        break;
                    }
                }
                if (pos >= end || tokens_[pos].text != ")") return std::nullopt;
                ++pos;

                if (name == "$clog2") {
                    if (args.size() != 1 || args[0].value <= 0) return std::nullopt;
                    return ConstEvalValue{clog2Value(args[0].value), 32, true};
                }
                if (name == "$signed") {
                    if (args.size() != 1) return std::nullopt;
                    return ConstEvalValue{args[0].value, args[0].width, true};
                }
                if (name == "$unsigned") {
                    if (args.size() != 1) return std::nullopt;
                    return ConstEvalValue{args[0].value, args[0].width, false};
                }
                if (name.starts_with("$")) return std::nullopt; // non-constant system function

                // User-defined pure constant function
                const auto fit = funcs_.find(name);
                if (fit == funcs_.end() || fit->second.params.size() != args.size()) {
                    return std::nullopt;
                }
                std::map<std::string, ConstEvalValue> fnLocals;
                for (std::size_t idx = 0; idx < args.size(); ++idx) {
                    fnLocals[fit->second.params[idx]] = args[idx];
                }
                return eval(fit->second.exprBegin, fit->second.exprEnd, &fnLocals, depth + 1);
            }
            std::optional<ConstEvalValue> resolved;
            if (locals) {
                if (const auto lit = locals->find(name); lit != locals->end()) resolved = lit->second;
            }
            if (!resolved) {
                if (const auto pit = params_.find(name); pit != params_.end()) resolved = pit->second;
            }
            if (!resolved) return std::nullopt; // runtime signal -> NOT a static constant
            // Support constant bit-select & part-select on parameters: POLICY[2], POLICY[3:1], POLICY[1+:2] (P03, P04)
            while (pos < end && tokens_[pos].text == "[") {
                ++pos;
                auto first = parseTernary(pos, end, locals, depth + 1);
                if (!first) return std::nullopt;
                if (pos < end && tokens_[pos].text == "]") {
                    ++pos;
                    if (first->value < 0 || first->value >= 64) return std::nullopt;
                    const std::uint64_t bit = (static_cast<std::uint64_t>(resolved->value) >> static_cast<unsigned>(first->value)) & 1ULL;
                    resolved = ConstEvalValue{static_cast<std::int64_t>(bit), 1, false};
                    continue;
                }
                int partMode = 0; // 1 = ':', 2 = '+:', 3 = '-:'
                if (pos < end && tokens_[pos].text == ":") { partMode = 1; ++pos; }
                else if (pos < end && tokens_[pos].text == "+:") { partMode = 2; ++pos; }
                else if (pos < end && tokens_[pos].text == "-:") { partMode = 3; ++pos; }
                else if (pos + 1 < end && tokens_[pos].text == "+" && tokens_[pos + 1].text == ":") { partMode = 2; pos += 2; }
                else if (pos + 1 < end && tokens_[pos].text == "-" && tokens_[pos + 1].text == ":") { partMode = 3; pos += 2; }
                else return std::nullopt;

                auto second = parseTernary(pos, end, locals, depth + 1);
                if (!second || pos >= end || tokens_[pos].text != "]") return std::nullopt;
                ++pos;
                std::int64_t lo = 0, hi = 0;
                if (partMode == 1) {
                    lo = std::min(first->value, second->value);
                    hi = std::max(first->value, second->value);
                } else if (partMode == 2) {
                    if (second->value <= 0 || second->value > 64) return std::nullopt;
                    lo = first->value;
                    hi = first->value + second->value - 1;
                } else {
                    if (second->value <= 0 || second->value > 64) return std::nullopt;
                    hi = first->value;
                    lo = first->value - second->value + 1;
                }
                if (lo < 0 || hi >= 64 || hi < lo) return std::nullopt;
                const std::size_t w = static_cast<std::size_t>(hi - lo + 1);
                const std::uint64_t m = (w >= 64) ? ~std::uint64_t{0} : ((std::uint64_t{1} << w) - 1ULL);
                const std::uint64_t slice = (static_cast<std::uint64_t>(resolved->value) >> static_cast<unsigned>(lo)) & m;
                resolved = ConstEvalValue{static_cast<std::int64_t>(slice), w, false};
            }
            return resolved;
        }
        return std::nullopt;
    }
};

} // namespace detail

inline std::vector<std::size_t> uninitializedPowerOnRegisters(
    const std::vector<parser::HdlToken>& tokens, const PowerOnPolicy& policy) {
    std::vector<std::size_t> result;
    if (policy.technology != FpgaTechnology::NonSram) return result;
    using parser::HdlTokenKind;
    for (std::size_t module = 0; module < tokens.size(); ++module) {
        if (tokens[module].text != "module") continue;
        auto end = module + 1;
        while (end < tokens.size() && tokens[end].text != "endmodule") ++end;
        bool supported = end < tokens.size();

        // 1. Collect raw parameter/localparam definitions and pure constant functions
        struct RawParamDef {
            std::string name;
            std::size_t exprBegin{0};
            std::size_t exprEnd{0};
        };
        std::vector<RawParamDef> rawParams;
        std::map<std::string, detail::PureConstFunction> constFuncs;
        std::map<std::string, std::size_t> signalWidths;

        for (auto at = module + 1; at < end; ++at) {
            if (tokens[at].text == "parameter" || tokens[at].text == "localparam") {
                int depth = 0;
                for (auto c = at + 1; c < end; ++c) {
                    const auto& t = tokens[c].text;
                    if (depth == 0 && (t == ";" || t == ")")) break;
                    if (t == "(" || t == "[" || t == "{") { ++depth; continue; }
                    if (t == ")" || t == "]" || t == "}") { --depth; continue; }
                    if (depth == 0 && t == "=" && c > at + 1 &&
                        tokens[c - 1].kind == HdlTokenKind::Identifier) {
                        const std::string name = tokens[c - 1].text;
                        auto vEnd = c + 1;
                        int vd = 0;
                        while (vEnd < end) {
                            const auto& vt = tokens[vEnd].text;
                            if (vd == 0 && (vt == "," || vt == ";" || vt == ")")) break;
                            if (vt == "(" || vt == "[" || vt == "{") ++vd;
                            else if (vt == ")" || vt == "]" || vt == "}") --vd;
                            ++vEnd;
                        }
                        rawParams.push_back({name, c + 1, vEnd});
                        c = vEnd > c ? vEnd - 1 : c;
                    }
                }
            } else if (tokens[at].text == "function") {
                auto fnEnd = at + 1;
                while (fnEnd < end && tokens[fnEnd].text != "endfunction") ++fnEnd;
                if (fnEnd >= end) { supported = false; break; }
                // Parse pure single-expression constant function:
                // `function [automatic] [type/range] name(input [type] p1, ...); [begin] name = expr; [end] endfunction`
                // or `function ... name; input p1; ...; name = expr; endfunction`
                auto hdrEnd = at + 1;
                while (hdrEnd < fnEnd && tokens[hdrEnd].text != ";") ++hdrEnd;
                if (hdrEnd < fnEnd) {
                    std::string fnName;
                    std::vector<std::string> fnParams;
                    // Look for ANSI parens `name(...)`
                    std::size_t openP = hdrEnd;
                    for (auto k = at + 1; k < hdrEnd; ++k) {
                        if (tokens[k].text == "(") { openP = k; break; }
                    }
                    if (openP < hdrEnd && openP > at + 1 &&
                        tokens[openP - 1].kind == HdlTokenKind::Identifier) {
                        fnName = tokens[openP - 1].text;
                        // Extract parameter names inside (...)
                        std::size_t closeP = openP + 1;
                        int pd = 1;
                        while (closeP < hdrEnd && pd > 0) {
                            if (tokens[closeP].text == "(") ++pd;
                            else if (tokens[closeP].text == ")") --pd;
                            if (pd > 0) ++closeP;
                        }
                        std::size_t seg = openP + 1;
                        for (auto k = openP + 1; k <= closeP; ++k) {
                            if (k == closeP || tokens[k].text == ",") {
                                // Last identifier before comma/closeP is param name
                                for (auto r = k; r > seg; --r) {
                                    if (tokens[r - 1].kind == HdlTokenKind::Identifier) {
                                        fnParams.push_back(tokens[r - 1].text);
                                        break;
                                    }
                                }
                                seg = k + 1;
                            }
                        }
                    } else if (hdrEnd > at + 1 &&
                               tokens[hdrEnd - 1].kind == HdlTokenKind::Identifier) {
                        fnName = tokens[hdrEnd - 1].text;
                    }
                    // Scan body for non-ANSI `input ...;` and single `fnName = expr;` or `return expr;`
                    bool pure = !fnName.empty();
                    std::size_t exprBegin = 0, exprEnd = 0;
                    bool foundExpr = false;
                    for (auto cur = hdrEnd + 1; cur < fnEnd;) {
                        const auto& w = tokens[cur].text;
                        if (w == "begin" || w == "end" || w == ";") { ++cur; continue; }
                        if (w == "input") {
                            auto sEnd = cur + 1;
                            while (sEnd < fnEnd && tokens[sEnd].text != ";") ++sEnd;
                            std::size_t seg = cur + 1;
                            for (auto k = cur + 1; k <= sEnd; ++k) {
                                if (k == sEnd || tokens[k].text == ",") {
                                    for (auto r = k; r > seg; --r) {
                                        if (tokens[r - 1].kind == HdlTokenKind::Identifier) {
                                            fnParams.push_back(tokens[r - 1].text);
                                            break;
                                        }
                                    }
                                    seg = k + 1;
                                }
                            }
                            cur = sEnd + 1;
                            continue;
                        }
                        if (w == "return") {
                            auto sEnd = cur + 1;
                            while (sEnd < fnEnd && tokens[sEnd].text != ";") ++sEnd;
                            if (foundExpr || sEnd >= fnEnd) { pure = false; break; }
                            exprBegin = cur + 1;
                            exprEnd = sEnd;
                            foundExpr = true;
                            cur = sEnd + 1;
                            continue;
                        }
                        if (tokens[cur].text == fnName && cur + 2 < fnEnd &&
                            tokens[cur + 1].text == "=") {
                            auto sEnd = cur + 2;
                            while (sEnd < fnEnd && tokens[sEnd].text != ";") ++sEnd;
                            if (foundExpr || sEnd >= fnEnd) { pure = false; break; }
                            exprBegin = cur + 2;
                            exprEnd = sEnd;
                            foundExpr = true;
                            cur = sEnd + 1;
                            continue;
                        }
                        pure = false;
                        break;
                    }
                    if (pure && foundExpr) {
                        constFuncs[fnName] = {fnName, std::move(fnParams), exprBegin, exprEnd};
                    }
                }
                at = fnEnd;
            }
        }

        // 2. Iteratively resolve parameter/localparam values (up to 16 passes for chains)
        std::map<std::string, detail::ConstEvalValue> constParams;
        for (int pass = 0; pass < 16; ++pass) {
            bool progress = false;
            detail::VerilogConstEvaluator evaluator(tokens, constParams, signalWidths, constFuncs);
            for (const auto& rp : rawParams) {
                if (constParams.contains(rp.name)) continue;
                if (const auto val = evaluator.eval(rp.exprBegin, rp.exprEnd)) {
                    constParams[rp.name] = *val;
                    progress = true;
                }
            }
            if (!progress) break;
        }

        // 3. Collect declared signal/reg/wire widths for `$bits(...)` and width-truncation tracking
        {
            detail::VerilogConstEvaluator evaluator(tokens, constParams, signalWidths, constFuncs);
            for (auto at = module + 1; at < end; ++at) {
                const auto& w = tokens[at].text;
                if (w != "reg" && w != "wire" && w != "logic" &&
                    w != "input" && w != "output" && w != "inout") continue;
                auto cur = at + 1;
                while (cur < end && (tokens[cur].text == "reg" || tokens[cur].text == "wire" ||
                                     tokens[cur].text == "logic" || tokens[cur].text == "signed" ||
                                     tokens[cur].text == "unsigned")) ++cur;
                std::size_t width = 1;
                if (cur < end && tokens[cur].text == "[") {
                    int bd = 0;
                    std::size_t bClose = end, bColon = end;
                    for (auto k = cur; k < end; ++k) {
                        if (tokens[k].text == "[") ++bd;
                        else if (tokens[k].text == "]") { if (--bd == 0) { bClose = k; break; } }
                        else if (bd == 1 && tokens[k].text == ":" && bColon == end) bColon = k;
                    }
                    if (bClose < end && bColon < bClose) {
                        const auto msb = evaluator.eval(cur + 1, bColon);
                        const auto lsb = evaluator.eval(bColon + 1, bClose);
                        if (msb && lsb) {
                            const auto lo = std::min(msb->value, lsb->value);
                            const auto hi = std::max(msb->value, lsb->value);
                            if (hi - lo >= 0 && hi - lo < 65536) {
                                width = static_cast<std::size_t>(hi - lo + 1);
                            }
                        }
                        cur = bClose + 1;
                    }
                }
                for (auto k = cur; k < end && tokens[k].text != ";" && tokens[k].text != ")"; ++k) {
                    const auto& t = tokens[k].text;
                    if (t == "input" || t == "output" || t == "inout" ||
                        t == "reg" || t == "wire" || t == "logic") break;
                    if (tokens[k].kind == HdlTokenKind::Identifier &&
                        (k + 1 >= end || tokens[k + 1].text == "," || tokens[k + 1].text == ";" ||
                         tokens[k + 1].text == ")" || tokens[k + 1].text == "=")) {
                        signalWidths.try_emplace(tokens[k].text, width);
                    }
                }
            }
        }

        // Re-run parameter resolution once more in case a parameter used $bits(sig)
        for (int pass = 0; pass < 4; ++pass) {
            bool progress = false;
            detail::VerilogConstEvaluator evaluator(tokens, constParams, signalWidths, constFuncs);
            for (const auto& rp : rawParams) {
                if (constParams.contains(rp.name)) continue;
                if (const auto val = evaluator.eval(rp.exprBegin, rp.exprEnd)) {
                    constParams[rp.name] = *val;
                    progress = true;
                }
            }
            if (!progress) break;
        }

        detail::VerilogConstEvaluator rhsEvaluator(tokens, constParams, signalWidths, constFuncs);

        std::set<std::string> initialTargets;
        std::map<std::pair<std::string, std::size_t>, std::size_t> clockedTargets;
        std::map<std::string, std::size_t> clockedOwners;
        const auto blockEnd = [&](std::size_t begin) {
            if (begin >= end) return tokens.size();
            if (tokens[begin].text != "begin") {
                while (begin < end && tokens[begin].text != ";") ++begin;
                return begin < end ? begin + 1 : tokens.size();
            }
            int depth = 1;
            for (auto at = begin + 1; at < end; ++at) {
                if (tokens[at].text == "begin") ++depth;
                else if (tokens[at].text == "end" && --depth == 0) return at + 1;
            }
            return tokens.size();
        };

        for (auto at = module + 1; at < end; ++at) {
            const auto& word = tokens[at].text;
            if (word == "parameter" || word == "localparam") {
                int depth = 0;
                while (at + 1 < end) {
                    ++at;
                    const auto& t = tokens[at].text;
                    if (t == "(" || t == "[" || t == "{") ++depth;
                    else if (t == ")" || t == "]" || t == "}") --depth;
                    else if (depth <= 0 && (t == ";" || t == ")")) break;
                }
                continue;
            }
            if (word == "function") {
                // If this function was verified as a pure constant helper, skip cleanly;
                // otherwise bail out conservatively.
                auto fnEnd = at + 1;
                while (fnEnd < end && tokens[fnEnd].text != "endfunction") ++fnEnd;
                bool isPureFn = false;
                for (const auto& [fname, _] : constFuncs) {
                    for (auto k = at + 1; k < fnEnd && tokens[k].text != ";"; ++k) {
                        if (tokens[k].text == fname) { isPureFn = true; break; }
                    }
                    if (isPureFn) break;
                }
                if (!isPureFn || fnEnd >= end) { supported = false; break; }
                at = fnEnd;
                continue;
            }
            if (word == "if" || word == "case" || word == "casex" || word == "casez" ||
                word == "for" || word == "while" || word == "repeat" || word == "generate" ||
                word == "task" || word == "assign" || word == "#" ||
                word == "`" || word == "fork") { supported = false; break; }
            if (word != "initial" && word != "always" && word != "always_ff") {
                if (word == "=") { supported = false; break; }
                continue;
            }
            const auto constructToken = at;
            const bool initial = word == "initial";
            auto body = at + 1;
            if (!initial) {
                if (body + 5 >= end || tokens[body].text != "@" || tokens[body + 1].text != "(" ||
                    (tokens[body + 2].text != "posedge" && tokens[body + 2].text != "negedge") ||
                    tokens[body + 3].kind != HdlTokenKind::Identifier || tokens[body + 4].text != ")") {
                    supported = false; break;
                }
                body += 5;
            }
            const auto next = blockEnd(body);
            if (next > end) { supported = false; break; }
            for (auto cursor = body; cursor < next;) {
                const auto& text = tokens[cursor].text;
                if (text == "begin" || text == "end" || text == ";") { ++cursor; continue; }
                if (cursor + 3 >= next || tokens[cursor].kind != HdlTokenKind::Identifier ||
                    (tokens[cursor + 1].text != "=" && tokens[cursor + 1].text != "<=")) {
                    supported = false; break;
                }
                const auto target = cursor;
                const auto rhsBegin = cursor + 2;
                cursor += 2;
                while (cursor < next && tokens[cursor].text != ";") {
                    const auto& rhs = tokens[cursor].text;
                    if (rhs == "=" || rhs == "<=" || rhs == "#" || rhs == "begin" || rhs == "end")
                        supported = false;
                    ++cursor;
                }
                if (cursor >= next) { supported = false; break; }
                if (initial) {
                    // Semantically evaluate constant RHS (supports $clog2, $bits, parameter chains,
                    // pure constant functions, arithmetic/shifts/ternary/concat, width truncation).
                    if (const auto evaluated = rhsEvaluator.eval(rhsBegin, cursor)) {
                        (void)evaluated; // static value is determinate & width-truncatable to target
                        initialTargets.insert(tokens[target].text);
                    }
                } else {
                    const auto [owner, inserted] =
                        clockedOwners.emplace(tokens[target].text, constructToken);
                    if (!inserted && owner->second != constructToken) supported = false;
                    clockedTargets.emplace(
                        std::pair{tokens[target].text, tokens[target].line}, target);
                }
                ++cursor;
            }
            at = next - 1;
        }
        if (supported) {
            for (const auto& [key, token] : clockedTargets) {
                const auto& name = key.first;
                if (initialTargets.contains(name) && policy.acceptInitialBlocks.value_or(true)) continue;
                result.push_back(token);
            }
        }
        module = end;
    }
    return result;
}
} // namespace fpga::analysis
