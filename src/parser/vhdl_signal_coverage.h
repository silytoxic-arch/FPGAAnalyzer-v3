#pragma once

#include "core/source.h"
#include "parser/design_parser.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace fpga::parser {

struct VhdlBitInterval {
    std::int64_t lo{0};
    std::int64_t hi{0};
};

struct VhdlAccessSpec {
    enum class Kind {
        Whole,
        Interval,
        Field,
        FieldInterval,
        ElementInterval,
        ElementDynamic,
        ElementField,
        ElementFieldInterval,
        DynamicElementInterval,
        DynamicElementField,
        Dynamic
    };
    Kind kind{Kind::Whole};
    std::int64_t lo{0};
    std::int64_t hi{0};
    std::int64_t subLo{0};
    std::int64_t subHi{0};
    std::string field;
};

struct VhdlArrayTypeInfo {
    std::optional<std::pair<std::int64_t, std::int64_t>> outerRange;
    std::optional<std::pair<std::int64_t, std::int64_t>> elementRange;
    std::string elementTypeName;
    bool multiDimOuter{false};
};

struct VhdlSignalDeclInfo {
    std::optional<std::pair<std::int64_t, std::int64_t>> bitRange;
    std::optional<std::pair<std::int64_t, std::int64_t>> elementBitRange;
    std::string typeName;
    bool isArrayOfComposite{false};
    bool hasRecordFields{false};
    std::map<std::string, std::optional<std::pair<std::int64_t, std::int64_t>>> recordFieldRanges;
    std::map<std::string, std::optional<std::pair<std::int64_t, std::int64_t>>> elementRecordFieldRanges;
};

struct VhdlProjectTypeContext {
    std::map<std::string, std::int64_t> intConstants;
    // record type lowercase name -> (field lowercase name -> optional bit range)
    std::map<std::string, std::map<std::string, std::optional<std::pair<std::int64_t, std::int64_t>>>> recordTypes;
    // custom array type lowercase name -> outer range & element type/range
    std::map<std::string, VhdlArrayTypeInfo> arrayTypes;
    // constrained subtype lowercase name -> bit/index range
    std::map<std::string, std::pair<std::int64_t, std::int64_t>> subtypeRanges;
};

struct VhdlBitCoverage {
    bool whole{false};
    bool dynamicWhole{false};
    std::vector<VhdlBitInterval> intervals;

    void addInterval(std::int64_t a, std::int64_t b) {
        if (whole) return;
        const std::int64_t lo = std::min(a, b);
        const std::int64_t hi = std::max(a, b);
        intervals.push_back({lo, hi});
        std::sort(intervals.begin(), intervals.end(), [](const auto& x, const auto& y) {
            return x.lo < y.lo || (x.lo == y.lo && x.hi < y.hi);
        });
        std::vector<VhdlBitInterval> merged;
        merged.reserve(intervals.size());
        for (const auto& iv : intervals) {
            if (!merged.empty() && iv.lo <= merged.back().hi + 1) {
                merged.back().hi = std::max(merged.back().hi, iv.hi);
            } else {
                merged.push_back(iv);
            }
        }
        intervals = std::move(merged);
    }

    [[nodiscard]] bool empty() const {
        return !whole && !dynamicWhole && intervals.empty();
    }

    [[nodiscard]] bool coversInterval(std::int64_t a, std::int64_t b) const {
        if (whole || dynamicWhole) return true;
        const std::int64_t lo = std::min(a, b);
        const std::int64_t hi = std::max(a, b);
        for (const auto& iv : intervals) {
            if (iv.lo <= lo && iv.hi >= hi) return true;
        }
        return false;
    }
};

struct VhdlElementCoverage {
    VhdlBitCoverage bits;
    std::map<std::string, VhdlBitCoverage> fields;

    [[nodiscard]] bool empty() const {
        return bits.empty() && fields.empty();
    }

    [[nodiscard]] bool coversField(
        const std::string& field,
        const std::map<std::string, std::optional<std::pair<std::int64_t, std::int64_t>>>& fieldRanges) const {
        if (bits.whole || bits.dynamicWhole) return true;
        const auto it = fields.find(field);
        if (it == fields.end()) return false;
        const auto fit = fieldRanges.find(field);
        if (fit != fieldRanges.end() && fit->second) {
            return it->second.coversInterval(fit->second->first, fit->second->second);
        }
        return it->second.whole || it->second.dynamicWhole;
    }

    [[nodiscard]] bool coversFieldInterval(const std::string& field, std::int64_t a, std::int64_t b) const {
        if (bits.whole || bits.dynamicWhole) return true;
        const auto it = fields.find(field);
        if (it == fields.end()) return false;
        return it->second.coversInterval(a, b);
    }

    [[nodiscard]] bool coversWholeElement(const VhdlSignalDeclInfo& decl) const {
        if (bits.whole || bits.dynamicWhole) return true;
        if (decl.elementBitRange) {
            return bits.coversInterval(decl.elementBitRange->first, decl.elementBitRange->second);
        }
        if (!decl.elementRecordFieldRanges.empty()) {
            for (const auto& [fname, _] : decl.elementRecordFieldRanges) {
                if (!coversField(fname, decl.elementRecordFieldRanges)) return false;
            }
            return true;
        }
        return false;
    }
};

struct VhdlDriverCoverage {
    bool whole{false};
    bool dynamicWhole{false};
    std::vector<VhdlBitInterval> intervals;
    std::map<std::string, VhdlBitCoverage> fields;
    std::map<std::int64_t, VhdlElementCoverage> elements;
    VhdlElementCoverage dynamicElementCov;

    void addInterval(std::int64_t a, std::int64_t b) {
        if (whole) return;
        const std::int64_t lo = std::min(a, b);
        const std::int64_t hi = std::max(a, b);
        intervals.push_back({lo, hi});
        std::sort(intervals.begin(), intervals.end(), [](const auto& x, const auto& y) {
            return x.lo < y.lo || (x.lo == y.lo && x.hi < y.hi);
        });
        std::vector<VhdlBitInterval> merged;
        merged.reserve(intervals.size());
        for (const auto& iv : intervals) {
            if (!merged.empty() && iv.lo <= merged.back().hi + 1) {
                merged.back().hi = std::max(merged.back().hi, iv.hi);
            } else {
                merged.push_back(iv);
            }
        }
        intervals = std::move(merged);
    }

    void addAccess(const VhdlAccessSpec& acc) {
        switch (acc.kind) {
        case VhdlAccessSpec::Kind::Whole:
            whole = true;
            intervals.clear();
            break;
        case VhdlAccessSpec::Kind::Dynamic:
            dynamicWhole = true;
            break;
        case VhdlAccessSpec::Kind::Interval:
            addInterval(acc.lo, acc.hi);
            break;
        case VhdlAccessSpec::Kind::Field:
            if (!acc.field.empty()) fields[acc.field].whole = true;
            break;
        case VhdlAccessSpec::Kind::FieldInterval:
            if (!acc.field.empty()) fields[acc.field].addInterval(acc.lo, acc.hi);
            break;
        case VhdlAccessSpec::Kind::ElementInterval: {
            const std::int64_t lo = std::min(acc.lo, acc.hi);
            const std::int64_t hi = std::max(acc.lo, acc.hi);
            if (hi - lo <= 256) {
                for (std::int64_t idx = lo; idx <= hi; ++idx) {
                    elements[idx].bits.addInterval(acc.subLo, acc.subHi);
                }
            }
            break;
        }
        case VhdlAccessSpec::Kind::ElementDynamic: {
            const std::int64_t lo = std::min(acc.lo, acc.hi);
            const std::int64_t hi = std::max(acc.lo, acc.hi);
            if (hi - lo <= 256) {
                for (std::int64_t idx = lo; idx <= hi; ++idx) {
                    elements[idx].bits.dynamicWhole = true;
                }
            }
            break;
        }
        case VhdlAccessSpec::Kind::ElementField: {
            if (acc.field.empty()) break;
            const std::int64_t lo = std::min(acc.lo, acc.hi);
            const std::int64_t hi = std::max(acc.lo, acc.hi);
            if (hi - lo <= 256) {
                for (std::int64_t idx = lo; idx <= hi; ++idx) {
                    elements[idx].fields[acc.field].whole = true;
                }
            }
            break;
        }
        case VhdlAccessSpec::Kind::ElementFieldInterval: {
            if (acc.field.empty()) break;
            const std::int64_t lo = std::min(acc.lo, acc.hi);
            const std::int64_t hi = std::max(acc.lo, acc.hi);
            if (hi - lo <= 256) {
                for (std::int64_t idx = lo; idx <= hi; ++idx) {
                    elements[idx].fields[acc.field].addInterval(acc.subLo, acc.subHi);
                }
            }
            break;
        }
        case VhdlAccessSpec::Kind::DynamicElementInterval:
            dynamicElementCov.bits.addInterval(acc.subLo, acc.subHi);
            break;
        case VhdlAccessSpec::Kind::DynamicElementField:
            if (!acc.field.empty()) dynamicElementCov.fields[acc.field].whole = true;
            break;
        }
    }

    [[nodiscard]] bool empty() const {
        return !whole && !dynamicWhole && intervals.empty() && fields.empty() &&
               elements.empty() && dynamicElementCov.empty();
    }

    [[nodiscard]] bool coversInterval(std::int64_t a, std::int64_t b) const {
        if (whole || dynamicWhole) return true;
        const std::int64_t lo = std::min(a, b);
        const std::int64_t hi = std::max(a, b);
        for (const auto& iv : intervals) {
            if (iv.lo <= lo && iv.hi >= hi) return true;
        }
        return false;
    }

    [[nodiscard]] bool coversSingleElementWhole(std::int64_t idx, const VhdlSignalDeclInfo& decl) const {
        if (coversInterval(idx, idx)) return true;
        if (dynamicElementCov.coversWholeElement(decl)) return true;
        if (const auto it = elements.find(idx); it != elements.end()) {
            return it->second.coversWholeElement(decl);
        }
        return false;
    }

    [[nodiscard]] bool coversOuterRange(std::int64_t a, std::int64_t b, const VhdlSignalDeclInfo& decl) const {
        const std::int64_t lo = std::min(a, b);
        const std::int64_t hi = std::max(a, b);
        if (coversInterval(lo, hi)) return true;
        if (dynamicElementCov.coversWholeElement(decl)) return true;
        if (!elements.empty() && hi - lo <= 1024) {
            for (std::int64_t idx = lo; idx <= hi; ++idx) {
                if (!coversSingleElementWhole(idx, decl)) return false;
            }
            return true;
        }
        return false;
    }

    [[nodiscard]] bool coversWhole(const VhdlSignalDeclInfo& decl) const {
        if (whole || dynamicWhole) return true;
        if (dynamicElementCov.coversWholeElement(decl)) return true;
        if (decl.bitRange) {
            return coversOuterRange(decl.bitRange->first, decl.bitRange->second, decl);
        }
        if (decl.hasRecordFields && !decl.recordFieldRanges.empty()) {
            for (const auto& [fname, frange] : decl.recordFieldRanges) {
                const auto it = fields.find(fname);
                if (it == fields.end()) return false;
                if (frange) {
                    if (!it->second.coversInterval(frange->first, frange->second)) return false;
                } else {
                    if (!it->second.whole && !it->second.dynamicWhole) return false;
                }
            }
            return true;
        }
        return false;
    }

    [[nodiscard]] bool coversAccess(const VhdlAccessSpec& read, const VhdlSignalDeclInfo& decl) const {
        if (whole) return true;
        switch (read.kind) {
        case VhdlAccessSpec::Kind::Whole:
        case VhdlAccessSpec::Kind::Dynamic:
            return coversWhole(decl);
        case VhdlAccessSpec::Kind::Interval:
            return coversOuterRange(read.lo, read.hi, decl);
        case VhdlAccessSpec::Kind::Field: {
            const auto it = fields.find(read.field);
            if (it == fields.end()) return false;
            const auto fit = decl.recordFieldRanges.find(read.field);
            if (fit != decl.recordFieldRanges.end() && fit->second) {
                return it->second.coversInterval(fit->second->first, fit->second->second);
            }
            return it->second.whole || it->second.dynamicWhole;
        }
        case VhdlAccessSpec::Kind::FieldInterval: {
            const auto it = fields.find(read.field);
            if (it == fields.end()) return false;
            return it->second.coversInterval(read.lo, read.hi);
        }
        case VhdlAccessSpec::Kind::ElementInterval: {
            const std::int64_t lo = std::min(read.lo, read.hi);
            const std::int64_t hi = std::max(read.lo, read.hi);
            if (coversInterval(lo, hi)) return true;
            if (dynamicElementCov.bits.coversInterval(read.subLo, read.subHi)) return true;
            if (hi - lo > 1024) return false;
            for (std::int64_t idx = lo; idx <= hi; ++idx) {
                if (coversInterval(idx, idx)) continue;
                const auto it = elements.find(idx);
                if (it == elements.end() || !it->second.bits.coversInterval(read.subLo, read.subHi)) {
                    return false;
                }
            }
            return true;
        }
        case VhdlAccessSpec::Kind::ElementDynamic: {
            return coversOuterRange(read.lo, read.hi, decl);
        }
        case VhdlAccessSpec::Kind::ElementField: {
            const std::int64_t lo = std::min(read.lo, read.hi);
            const std::int64_t hi = std::max(read.lo, read.hi);
            if (coversInterval(lo, hi)) return true;
            if (dynamicElementCov.coversField(read.field, decl.elementRecordFieldRanges)) return true;
            if (hi - lo > 1024) return false;
            for (std::int64_t idx = lo; idx <= hi; ++idx) {
                if (coversInterval(idx, idx)) continue;
                const auto it = elements.find(idx);
                if (it == elements.end() ||
                    !it->second.coversField(read.field, decl.elementRecordFieldRanges)) {
                    return false;
                }
            }
            return true;
        }
        case VhdlAccessSpec::Kind::ElementFieldInterval: {
            const std::int64_t lo = std::min(read.lo, read.hi);
            const std::int64_t hi = std::max(read.lo, read.hi);
            if (coversInterval(lo, hi)) return true;
            if (dynamicElementCov.coversFieldInterval(read.field, read.subLo, read.subHi)) return true;
            if (hi - lo > 1024) return false;
            for (std::int64_t idx = lo; idx <= hi; ++idx) {
                if (coversInterval(idx, idx)) continue;
                const auto it = elements.find(idx);
                if (it == elements.end() ||
                    !it->second.coversFieldInterval(read.field, read.subLo, read.subHi)) {
                    return false;
                }
            }
            return true;
        }
        case VhdlAccessSpec::Kind::DynamicElementInterval: {
            if (coversWhole(decl)) return true;
            if (dynamicElementCov.bits.coversInterval(read.subLo, read.subHi)) return true;
            if (decl.bitRange) {
                const auto [lo, hi] = *decl.bitRange;
                if (hi - lo <= 1024) {
                    for (std::int64_t idx = lo; idx <= hi; ++idx) {
                        if (coversInterval(idx, idx)) continue;
                        const auto it = elements.find(idx);
                        if (it == elements.end() || !it->second.bits.coversInterval(read.subLo, read.subHi)) {
                            return false;
                        }
                    }
                    return true;
                }
            }
            return false;
        }
        case VhdlAccessSpec::Kind::DynamicElementField: {
            if (coversWhole(decl)) return true;
            if (dynamicElementCov.coversField(read.field, decl.elementRecordFieldRanges)) return true;
            if (decl.bitRange) {
                const auto [lo, hi] = *decl.bitRange;
                if (hi - lo <= 1024) {
                    for (std::int64_t idx = lo; idx <= hi; ++idx) {
                        if (coversInterval(idx, idx)) continue;
                        const auto it = elements.find(idx);
                        if (it == elements.end() ||
                            !it->second.coversField(read.field, decl.elementRecordFieldRanges)) {
                            return false;
                        }
                    }
                    return true;
                }
            }
            return false;
        }
        }
        return false;
    }
};

namespace vhdl_cov_detail {

inline std::string toLowerCopy(std::string_view text) {
    std::string out(text);
    for (char& ch : out) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return out;
}

inline bool isStaticAttrName(std::string_view w) {
    static const std::set<std::string_view> attrs{
        "range", "reverse_range", "length", "left", "right", "high", "low",
        "ascending", "subtype", "base", "pos", "val", "succ", "pred",
        "leftof", "rightof", "image", "value", "event", "active", "last_event",
        "last_active", "quiet", "stable", "transaction"
    };
    return attrs.contains(w);
}

inline std::optional<std::int64_t> parseSimpleIntLiteral(std::string_view text) {
    std::string clean;
    clean.reserve(text.size());
    for (char c : text) {
        if (c != '_') clean.push_back(c);
    }
    if (clean.empty()) return std::nullopt;
    for (char c : clean) {
        if (!std::isdigit(static_cast<unsigned char>(c))) return std::nullopt;
    }
    try {
        return std::stoll(clean);
    } catch (...) {
        return std::nullopt;
    }
}

// Evaluate bounded integer constant expression (`+`, `-`, `*`, `/`, parentheses, literals, known constants)
inline std::optional<std::int64_t> evalConstIntExpr(
    const std::vector<HdlToken>& tokens, std::size_t begin, std::size_t end,
    const std::map<std::string, std::int64_t>& constants) {
    std::size_t pos = begin;
    auto parseExpr = [&](auto& self) -> std::optional<std::int64_t> {
        auto parseFactor = [&](auto& selfFactor) -> std::optional<std::int64_t> {
            if (pos >= end) return std::nullopt;
            if (tokens[pos].text == "+") { ++pos; return selfFactor(selfFactor); }
            if (tokens[pos].text == "-") {
                ++pos;
                auto v = selfFactor(selfFactor);
                return v ? std::optional<std::int64_t>(-*v) : std::nullopt;
            }
            if (tokens[pos].text == "(") {
                ++pos;
                auto v = self(self);
                if (!v || pos >= end || tokens[pos].text != ")") return std::nullopt;
                ++pos;
                return v;
            }
            if (tokens[pos].kind == HdlTokenKind::Number) {
                auto v = parseSimpleIntLiteral(tokens[pos].text);
                if (!v) return std::nullopt;
                ++pos;
                return v;
            }
            if (tokens[pos].kind == HdlTokenKind::Identifier) {
                const auto name = toLowerCopy(tokens[pos].text);
                const auto it = constants.find(name);
                if (it == constants.end()) return std::nullopt;
                ++pos;
                return it->second;
            }
            return std::nullopt;
        };
        auto parseTerm = [&]() -> std::optional<std::int64_t> {
            auto lhs = parseFactor(parseFactor);
            if (!lhs) return std::nullopt;
            while (pos < end && (tokens[pos].text == "*" || tokens[pos].text == "/")) {
                const bool mul = tokens[pos].text == "*";
                ++pos;
                auto rhs = parseFactor(parseFactor);
                if (!rhs) return std::nullopt;
                if (!mul && *rhs == 0) return std::nullopt;
                lhs = mul ? (*lhs * *rhs) : (*lhs / *rhs);
            }
            return lhs;
        };
        auto lhs = parseTerm();
        if (!lhs) return std::nullopt;
        while (pos < end && (tokens[pos].text == "+" || tokens[pos].text == "-")) {
            const bool add = tokens[pos].text == "+";
            ++pos;
            auto rhs = parseTerm();
            if (!rhs) return std::nullopt;
            lhs = add ? (*lhs + *rhs) : (*lhs - *rhs);
        }
        return lhs;
    };
    auto val = parseExpr(parseExpr);
    if (!val || pos != end) return std::nullopt;
    return val;
}

// Parse `(hi downto lo)` or `(lo to hi)` range inside parentheses starting at `openParen`
inline std::optional<std::pair<std::int64_t, std::int64_t>> parseParenRange(
    const std::vector<HdlToken>& tokens, std::size_t openParen, std::size_t limit,
    const std::map<std::string, std::int64_t>& constants,
    std::size_t* outAfterParen = nullptr,
    bool* outMultiDim = nullptr) {
    if (openParen >= limit || tokens[openParen].text != "(") return std::nullopt;
    int depth = 0;
    std::size_t closeParen = limit;
    for (std::size_t k = openParen; k < limit; ++k) {
        if (tokens[k].text == "(") ++depth;
        else if (tokens[k].text == ")" && --depth == 0) { closeParen = k; break; }
    }
    if (closeParen >= limit) return std::nullopt;
    if (outAfterParen) *outAfterParen = closeParen + 1;
    std::optional<std::size_t> dirPos;
    int inner = 0;
    for (std::size_t k = openParen + 1; k < closeParen; ++k) {
        if (tokens[k].text == "(") ++inner;
        else if (tokens[k].text == ")" && inner > 0) --inner;
        else if (inner == 0) {
            if (tokens[k].text == ",") {
                if (outMultiDim) *outMultiDim = true;
                return std::nullopt;
            }
            const auto w = toLowerCopy(tokens[k].text);
            if (w == "downto" || w == "to") { dirPos = k; break; }
        }
    }
    if (!dirPos) return std::nullopt;
    const auto lhs = evalConstIntExpr(tokens, openParen + 1, *dirPos, constants);
    const auto rhs = evalConstIntExpr(tokens, *dirPos + 1, closeParen, constants);
    if (!lhs || !rhs) return std::nullopt;
    return std::pair<std::int64_t, std::int64_t>{std::min(*lhs, *rhs), std::max(*lhs, *rhs)};
}

// Parse a VHDL access suffix starting at `suffixBegin` (immediately after signal identifier) up to `limit`
inline VhdlAccessSpec parseVhdlAccessSpec(
    const std::vector<HdlToken>& tokens, std::size_t suffixBegin, std::size_t limit,
    const std::map<std::string, std::int64_t>& constants,
    std::size_t* outEndPos = nullptr) {
    VhdlAccessSpec spec;
    std::size_t pos = suffixBegin;

    auto parseIndexParen = [&](std::size_t pOpen, std::size_t& outAfter,
                               std::optional<std::pair<std::int64_t, std::int64_t>>& outInterval,
                               bool& outIsWholeRange) -> bool {
        int d = 0;
        std::size_t pClose = limit;
        for (std::size_t k = pOpen; k < limit; ++k) {
            if (tokens[k].text == "(") ++d;
            else if (tokens[k].text == ")" && --d == 0) { pClose = k; break; }
        }
        if (pClose >= limit) return false;
        outAfter = pClose + 1;
        // Check for `<obj>'range` / `<obj>'reverse_range`
        for (std::size_t k = pOpen + 1; k + 2 <= pClose; ++k) {
            if (tokens[k].text == "'" && k + 1 < pClose) {
                const auto attr = toLowerCopy(tokens[k + 1].text);
                if (attr == "range" || attr == "reverse_range") {
                    outIsWholeRange = true;
                    return true;
                }
            }
        }
        // Check for slice `a downto b` / `a to b`
        std::optional<std::size_t> dirPos;
        int inner = 0;
        for (std::size_t k = pOpen + 1; k < pClose; ++k) {
            if (tokens[k].text == "(") ++inner;
            else if (tokens[k].text == ")" && inner > 0) --inner;
            else if (inner == 0) {
                const auto w = toLowerCopy(tokens[k].text);
                if (w == "downto" || w == "to") { dirPos = k; break; }
                if (w == ",") {
                    // Multi-dimensional index -> treat conservatively as dynamic
                    return true;
                }
            }
        }
        if (dirPos) {
            const auto lhs = evalConstIntExpr(tokens, pOpen + 1, *dirPos, constants);
            const auto rhs = evalConstIntExpr(tokens, *dirPos + 1, pClose, constants);
            if (lhs && rhs) {
                outInterval = std::pair<std::int64_t, std::int64_t>{std::min(*lhs, *rhs), std::max(*lhs, *rhs)};
            }
            return true;
        }
        if (const auto single = evalConstIntExpr(tokens, pOpen + 1, pClose, constants)) {
            outInterval = std::pair<std::int64_t, std::int64_t>{*single, *single};
        }
        return true;
    };

    if (pos < limit && tokens[pos].text == "." && pos + 1 < limit &&
        tokens[pos + 1].kind == HdlTokenKind::Identifier) {
        spec.kind = VhdlAccessSpec::Kind::Field;
        spec.field = toLowerCopy(tokens[pos + 1].text);
        pos += 2;
        if (pos < limit && tokens[pos].text == "(") {
            std::size_t afterP = pos;
            std::optional<std::pair<std::int64_t, std::int64_t>> iv;
            bool wholeR = false;
            if (parseIndexParen(pos, afterP, iv, wholeR)) {
                pos = afterP;
                if (iv) {
                    spec.kind = VhdlAccessSpec::Kind::FieldInterval;
                    spec.lo = iv->first;
                    spec.hi = iv->second;
                }
            }
        }
    } else if (pos < limit && tokens[pos].text == "(") {
        std::size_t afterP = pos;
        std::optional<std::pair<std::int64_t, std::int64_t>> iv;
        bool wholeR = false;
        if (parseIndexParen(pos, afterP, iv, wholeR)) {
            pos = afterP;
            if (wholeR) {
                spec.kind = VhdlAccessSpec::Kind::Whole;
            } else if (iv) {
                spec.kind = VhdlAccessSpec::Kind::Interval;
                spec.lo = iv->first;
                spec.hi = iv->second;
            } else {
                spec.kind = VhdlAccessSpec::Kind::Dynamic;
            }
            // Handle 2nd-level suffix on array elements: `arr(k)(sub)` or `arr(k).field[(sub)]`
            if (pos < limit && tokens[pos].text == "(") {
                std::size_t afterSub = pos;
                std::optional<std::pair<std::int64_t, std::int64_t>> subIv;
                bool subWholeR = false;
                if (parseIndexParen(pos, afterSub, subIv, subWholeR)) {
                    pos = afterSub;
                    if (iv) {
                        if (subWholeR) {
                            spec.kind = VhdlAccessSpec::Kind::Interval;
                            spec.lo = iv->first;
                            spec.hi = iv->second;
                        } else if (subIv) {
                            spec.kind = VhdlAccessSpec::Kind::ElementInterval;
                            spec.lo = iv->first;
                            spec.hi = iv->second;
                            spec.subLo = subIv->first;
                            spec.subHi = subIv->second;
                        } else {
                            spec.kind = VhdlAccessSpec::Kind::ElementDynamic;
                            spec.lo = iv->first;
                            spec.hi = iv->second;
                        }
                    } else if (!wholeR) {
                        if (subIv) {
                            spec.kind = VhdlAccessSpec::Kind::DynamicElementInterval;
                            spec.subLo = subIv->first;
                            spec.subHi = subIv->second;
                        } else {
                            spec.kind = VhdlAccessSpec::Kind::Dynamic;
                        }
                    }
                }
            } else if (pos < limit && tokens[pos].text == "." && pos + 1 < limit &&
                       tokens[pos + 1].kind == HdlTokenKind::Identifier) {
                const auto fName = toLowerCopy(tokens[pos + 1].text);
                pos += 2;
                std::optional<std::pair<std::int64_t, std::int64_t>> subIv;
                bool subWholeR = false;
                if (pos < limit && tokens[pos].text == "(") {
                    std::size_t afterSub = pos;
                    if (parseIndexParen(pos, afterSub, subIv, subWholeR)) {
                        pos = afterSub;
                    }
                }
                if (iv) {
                    spec.lo = iv->first;
                    spec.hi = iv->second;
                    spec.field = fName;
                    if (subIv && !subWholeR) {
                        spec.kind = VhdlAccessSpec::Kind::ElementFieldInterval;
                        spec.subLo = subIv->first;
                        spec.subHi = subIv->second;
                    } else {
                        spec.kind = VhdlAccessSpec::Kind::ElementField;
                    }
                } else {
                    spec.kind = VhdlAccessSpec::Kind::DynamicElementField;
                    spec.field = fName;
                }
            }
            // Skip any deeper chained suffixes (3+ levels) conservatively
            while (pos < limit) {
                if (tokens[pos].text == "." && pos + 1 < limit &&
                    tokens[pos + 1].kind == HdlTokenKind::Identifier) {
                    pos += 2;
                } else if (tokens[pos].text == "(") {
                    int d = 0;
                    std::size_t k = pos;
                    while (k < limit) {
                        if (tokens[k].text == "(") ++d;
                        else if (tokens[k].text == ")" && --d == 0) { ++k; break; }
                        ++k;
                    }
                    pos = k;
                } else {
                    break;
                }
            }
        }
    }
    if (outEndPos) *outEndPos = pos;
    return spec;
}

inline void collectRecordsAndConstantsFromTokens(
    const std::vector<HdlToken>& tokens,
    VhdlProjectTypeContext& ctx,
    bool packageScopeOnly = false) {
    auto scanRange = [&](std::size_t begin, std::size_t end) {
        // 1. Collect integer/natural/positive constants (and entity generic defaults)
        for (int pass = 0; pass < 3; ++pass) {
            bool changed = false;
            for (std::size_t k = begin; k + 4 < end; ++k) {
                if (toLowerCopy(tokens[k].text) == "generic" && k + 1 < end && tokens[k + 1].text == "(") {
                    int d = 0;
                    std::size_t gEnd = k + 1;
                    for (; gEnd < end; ++gEnd) {
                        if (tokens[gEnd].text == "(") ++d;
                        else if (tokens[gEnd].text == ")" && --d == 0) break;
                    }
                    std::size_t cur = k + 2;
                    while (cur < gEnd) {
                        std::size_t itemEnd = cur;
                        int id = 0;
                        while (itemEnd < gEnd) {
                            if (tokens[itemEnd].text == "(") ++id;
                            else if (tokens[itemEnd].text == ")" && id > 0) --id;
                            else if (tokens[itemEnd].text == ";" && id == 0) break;
                            ++itemEnd;
                        }
                        std::size_t colon = cur;
                        while (colon < itemEnd && tokens[colon].text != ":") ++colon;
                        if (colon + 1 < itemEnd) {
                            const auto tword = toLowerCopy(tokens[colon + 1].text);
                            if (tword == "integer" || tword == "natural" || tword == "positive") {
                                std::size_t rhsBegin = itemEnd;
                                for (std::size_t a = colon + 2; a < itemEnd; ++a) {
                                    if (tokens[a].text == ":=") { rhsBegin = a + 1; break; }
                                    if (tokens[a].text == ":" && a + 1 < itemEnd && tokens[a + 1].text == "=") {
                                        rhsBegin = a + 2;
                                        break;
                                    }
                                }
                                if (rhsBegin < itemEnd) {
                                    if (const auto val = evalConstIntExpr(tokens, rhsBegin, itemEnd, ctx.intConstants)) {
                                        for (std::size_t n = cur; n < colon; ++n) {
                                            if (tokens[n].kind == HdlTokenKind::Identifier) {
                                                if (ctx.intConstants.try_emplace(toLowerCopy(tokens[n].text), *val).second) {
                                                    changed = true;
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                        cur = itemEnd + 1;
                    }
                    k = gEnd;
                    continue;
                }
                if (toLowerCopy(tokens[k].text) != "constant" ||
                    tokens[k + 1].kind != HdlTokenKind::Identifier ||
                    tokens[k + 2].text != ":") continue;
                const auto cname = toLowerCopy(tokens[k + 1].text);
                const auto tword = toLowerCopy(tokens[k + 3].text);
                if (tword != "integer" && tword != "natural" && tword != "positive") continue;
                std::size_t rhsBegin = end;
                for (std::size_t a = k + 4; a < end && tokens[a].text != ";"; ++a) {
                    if (tokens[a].text == ":=") { rhsBegin = a + 1; break; }
                    if (tokens[a].text == ":" && a + 1 < end && tokens[a + 1].text == "=") {
                        rhsBegin = a + 2;
                        break;
                    }
                }
                if (rhsBegin >= end) continue;
                std::size_t semi = rhsBegin;
                while (semi < end && tokens[semi].text != ";") ++semi;
                if (semi >= end) break;
                if (const auto val = evalConstIntExpr(tokens, rhsBegin, semi, ctx.intConstants)) {
                    if (ctx.intConstants.try_emplace(cname, *val).second) changed = true;
                }
                k = semi;
            }
            if (!changed) break;
        }
        // 2. Collect `type <name> is record ... end record;`
        for (std::size_t k = begin; k + 4 < end; ++k) {
            if (toLowerCopy(tokens[k].text) != "type" ||
                tokens[k + 1].kind != HdlTokenKind::Identifier ||
                toLowerCopy(tokens[k + 2].text) != "is" ||
                toLowerCopy(tokens[k + 3].text) != "record") continue;
            const auto recName = toLowerCopy(tokens[k + 1].text);
            auto& fields = ctx.recordTypes[recName];
            std::size_t cur = k + 4;
            while (cur + 1 < end) {
                if (toLowerCopy(tokens[cur].text) == "end" &&
                    toLowerCopy(tokens[cur + 1].text) == "record") {
                    cur += 2;
                    break;
                }
                std::size_t colon = cur;
                while (colon < end && tokens[colon].text != ":" && tokens[colon].text != ";") {
                    if (toLowerCopy(tokens[colon].text) == "end") break;
                    ++colon;
                }
                if (colon >= end || tokens[colon].text != ":") { ++cur; continue; }
                std::size_t semi = colon + 1;
                while (semi < end && tokens[semi].text != ";") ++semi;
                std::optional<std::pair<std::int64_t, std::int64_t>> frange;
                for (std::size_t t = colon + 1; t < semi; ++t) {
                    if (tokens[t].text == "(") {
                        frange = parseParenRange(tokens, t, semi, ctx.intConstants);
                        break;
                    }
                }
                for (std::size_t n = cur; n < colon; ++n) {
                    if (tokens[n].kind == HdlTokenKind::Identifier) {
                        fields.try_emplace(toLowerCopy(tokens[n].text), frange);
                    }
                }
                cur = (semi < end) ? semi + 1 : end;
            }
            k = cur;
        }
        // 3. Collect `subtype <name> is <base>[(range)];` and `type <name> is array (...) of <elem>[(range)];`
        // Two passes so array types referencing subtypes (or subtypes referencing array types) resolve cleanly.
        for (int pass = 0; pass < 2; ++pass) {
            for (std::size_t k = begin; k + 4 < end; ++k) {
                const auto kw = toLowerCopy(tokens[k].text);
                if (kw == "subtype" &&
                    tokens[k + 1].kind == HdlTokenKind::Identifier &&
                    toLowerCopy(tokens[k + 2].text) == "is") {
                    const auto subName = toLowerCopy(tokens[k + 1].text);
                    std::size_t semi = k + 3;
                    while (semi < end && tokens[semi].text != ";") ++semi;
                    std::size_t baseTok = k + 3;
                    while (baseTok + 2 < semi && tokens[baseTok + 1].text == ".") baseTok += 2;
                    const auto baseName = (baseTok < semi && tokens[baseTok].kind == HdlTokenKind::Identifier)
                                              ? toLowerCopy(tokens[baseTok].text)
                                              : std::string{};
                    std::optional<std::pair<std::int64_t, std::int64_t>> range;
                    for (std::size_t t = baseTok + 1; t < semi; ++t) {
                        if (tokens[t].text == "(") {
                            range = parseParenRange(tokens, t, semi, ctx.intConstants);
                            break;
                        }
                    }
                    if (const auto ait = ctx.arrayTypes.find(baseName); ait != ctx.arrayTypes.end()) {
                        VhdlArrayTypeInfo info = ait->second;
                        if (range) info.outerRange = range;
                        ctx.arrayTypes[subName] = std::move(info);
                    } else if (const auto rit = ctx.recordTypes.find(baseName); rit != ctx.recordTypes.end()) {
                        ctx.recordTypes[subName] = rit->second;
                    } else if (range) {
                        ctx.subtypeRanges[subName] = *range;
                    } else if (const auto sit = ctx.subtypeRanges.find(baseName); sit != ctx.subtypeRanges.end()) {
                        ctx.subtypeRanges[subName] = sit->second;
                    }
                    k = semi;
                    continue;
                }
                if (kw == "type" &&
                    tokens[k + 1].kind == HdlTokenKind::Identifier &&
                    toLowerCopy(tokens[k + 2].text) == "is" &&
                    toLowerCopy(tokens[k + 3].text) == "array") {
                    const auto arrName = toLowerCopy(tokens[k + 1].text);
                    std::size_t semi = k + 4;
                    while (semi < end && tokens[semi].text != ";") ++semi;
                    std::size_t cur = k + 4;
                    VhdlArrayTypeInfo info;
                    if (cur < semi && tokens[cur].text == "(") {
                        std::size_t afterOuter = cur;
                        bool multiDim = false;
                        info.outerRange = parseParenRange(tokens, cur, semi, ctx.intConstants, &afterOuter, &multiDim);
                        info.multiDimOuter = multiDim;
                        cur = afterOuter;
                    }
                    while (cur < semi && toLowerCopy(tokens[cur].text) != "of") ++cur;
                    if (cur < semi && toLowerCopy(tokens[cur].text) == "of") {
                        ++cur;
                        while (cur + 2 < semi && tokens[cur + 1].text == ".") cur += 2;
                        if (cur < semi && tokens[cur].kind == HdlTokenKind::Identifier) {
                            info.elementTypeName = toLowerCopy(tokens[cur].text);
                            for (std::size_t t = cur + 1; t < semi; ++t) {
                                if (tokens[t].text == "(") {
                                    info.elementRange = parseParenRange(tokens, t, semi, ctx.intConstants);
                                    break;
                                }
                            }
                            if (!info.elementRange) {
                                if (const auto sit = ctx.subtypeRanges.find(info.elementTypeName);
                                    sit != ctx.subtypeRanges.end()) {
                                    info.elementRange = sit->second;
                                }
                            }
                        }
                    }
                    ctx.arrayTypes[arrName] = std::move(info);
                    k = semi;
                }
            }
        }
    };

    if (!packageScopeOnly) {
        scanRange(0, tokens.size());
        return;
    }
    for (std::size_t i = 0; i + 3 < tokens.size(); ++i) {
        if (toLowerCopy(tokens[i].text) != "package" ||
            (i > 0 && toLowerCopy(tokens[i - 1].text) == "end")) continue;
        if (toLowerCopy(tokens[i + 1].text) == "body") continue;
        std::size_t pEnd = i + 2;
        while (pEnd + 1 < tokens.size()) {
            if (toLowerCopy(tokens[pEnd].text) == "end" &&
                (toLowerCopy(tokens[pEnd + 1].text) == "package" ||
                 toLowerCopy(tokens[pEnd + 1].text) == toLowerCopy(tokens[i + 1].text))) break;
            ++pEnd;
        }
        scanRange(i + 2, pEnd);
        i = pEnd;
    }
}

inline VhdlSignalDeclInfo resolveSignalDeclInfo(
    const std::vector<HdlToken>& tokens, std::size_t typeBegin, std::size_t typeEnd,
    const VhdlProjectTypeContext& ctx) {
    VhdlSignalDeclInfo info;
    if (typeBegin >= typeEnd) return info;
    std::size_t typeTok = typeBegin;
    // Skip library/package prefix `work.pkg.type_t`
    while (typeTok + 2 < typeEnd && tokens[typeTok + 1].text == ".") typeTok += 2;
    if (tokens[typeTok].kind == HdlTokenKind::Identifier) {
        info.typeName = toLowerCopy(tokens[typeTok].text);
    }
    for (std::size_t k = typeTok + 1; k < typeEnd; ++k) {
        if (tokens[k].text == "(") {
            info.bitRange = parseParenRange(tokens, k, typeEnd, ctx.intConstants);
            break;
        }
    }
    if (const auto ait = ctx.arrayTypes.find(info.typeName); ait != ctx.arrayTypes.end()) {
        const auto& arr = ait->second;
        if (!info.bitRange && arr.outerRange && !arr.multiDimOuter) {
            info.bitRange = arr.outerRange;
        }
        if (arr.elementRange) {
            info.elementBitRange = arr.elementRange;
            info.isArrayOfComposite = true;
        }
        if (const auto erit = ctx.recordTypes.find(arr.elementTypeName);
            erit != ctx.recordTypes.end() && !erit->second.empty()) {
            info.elementRecordFieldRanges = erit->second;
            info.isArrayOfComposite = true;
        }
    } else if (!info.bitRange) {
        if (const auto sit = ctx.subtypeRanges.find(info.typeName); sit != ctx.subtypeRanges.end()) {
            info.bitRange = sit->second;
        }
    }
    if (const auto rit = ctx.recordTypes.find(info.typeName); rit != ctx.recordTypes.end() && !rit->second.empty()) {
        info.hasRecordFields = true;
        info.recordFieldRanges = rit->second;
    }
    return info;
}

} // namespace vhdl_cov_detail

} // namespace fpga::parser
