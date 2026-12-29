#pragma once

#include "parser/design_parser.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fpga::analysis::detail {

struct FunctionReturnWidthMismatch {
    std::size_t token{};
    std::size_t returnWidth{};
    std::size_t inputWidth{};
};

[[nodiscard]] inline std::vector<FunctionReturnWidthMismatch> functionReturnWidthMismatches(
    const std::vector<parser::HdlToken>& tokens) {
    using parser::HdlTokenKind;
    std::vector<FunctionReturnWidthMismatch> found;
    const auto decimal = [&](std::size_t i) -> std::optional<std::size_t> {
        if (i >= tokens.size() || tokens[i].kind != HdlTokenKind::Number) return {};
        std::size_t value = 0;
        const auto& text = tokens[i].text;
        const auto [last, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        if (error != std::errc{} || last != text.data() + text.size() || value > 65535) return {};
        return value;
    };
    std::map<std::string, long long> moduleParams;
    const auto evalConstExpr = [&](std::size_t begin, std::size_t limit) -> std::optional<long long> {
        std::function<std::optional<long long>(std::size_t, std::size_t)> eval =
            [&](std::size_t first, std::size_t last) -> std::optional<long long> {
            while (first < last && tokens[first].text == "(" && tokens[last - 1].text == ")") {
                int depth = 0;
                bool wraps = true;
                for (auto k = first; k < last; ++k) {
                    if (tokens[k].text == "(") ++depth;
                    else if (tokens[k].text == ")") --depth;
                    if (depth == 0 && k + 1 < last) { wraps = false; break; }
                    if (depth < 0) return {};
                }
                if (!wraps || depth != 0) break;
                ++first;
                --last;
            }
            if (first >= last) return {};
            int depth = 0;
            for (auto k = last; k > first;) {
                --k;
                if (tokens[k].text == ")") ++depth;
                else if (tokens[k].text == "(") --depth;
                else if (depth == 0 && (tokens[k].text == "+" || tokens[k].text == "-") && k > first) {
                    const auto l = eval(first, k);
                    const auto r = eval(k + 1, last);
                    if (!l || !r) return {};
                    return tokens[k].text == "+" ? (*l + *r) : (*l - *r);
                }
            }
            depth = 0;
            for (auto k = last; k > first;) {
                --k;
                if (tokens[k].text == ")") ++depth;
                else if (tokens[k].text == "(") --depth;
                else if (depth == 0 && (tokens[k].text == "*" || tokens[k].text == "/") && k > first) {
                    const auto l = eval(first, k);
                    const auto r = eval(k + 1, last);
                    if (!l || !r) return {};
                    if (tokens[k].text == "/") {
                        if (*r == 0) return {};
                        return *l / *r;
                    }
                    return *l * *r;
                }
            }
            if (last == first + 1) {
                if (const auto d = decimal(first)) return static_cast<long long>(*d);
                if (tokens[first].kind == HdlTokenKind::Identifier) {
                    const auto it = moduleParams.find(tokens[first].text);
                    if (it != moduleParams.end()) return it->second;
                }
            }
            return {};
        };
        return eval(begin, limit);
    };
    const auto parseRange = [&](std::size_t open, std::size_t limit)
        -> std::optional<std::pair<std::size_t, std::size_t>> {
        if (open >= limit || tokens[open].text != "[") return {};
        int bDepth = 0;
        std::size_t close = limit;
        std::size_t colon = limit;
        for (auto k = open; k < limit; ++k) {
            if (tokens[k].text == "[") ++bDepth;
            else if (tokens[k].text == "]") {
                if (--bDepth == 0) { close = k; break; }
            } else if (bDepth == 1 && tokens[k].text == ":" && colon == limit) {
                colon = k;
            }
        }
        if (close == limit || colon == limit || colon <= open + 1 || colon + 1 >= close) return {};
        const auto left = evalConstExpr(open + 1, colon);
        const auto right = evalConstExpr(colon + 1, close);
        if (!left || !right) return {};
        const long long diff = *left > *right ? (*left - *right + 1) : (*right - *left + 1);
        if (diff <= 0 || diff > 65536) return {};
        return std::pair<std::size_t, std::size_t>{static_cast<std::size_t>(diff), close};
    };
    for (auto function = std::size_t{0}; function < tokens.size(); ++function) {
        if (tokens[function].kind == HdlTokenKind::Identifier &&
            (tokens[function].text == "module" || tokens[function].text == "endmodule")) {
            moduleParams.clear();
            continue;
        }
        if (tokens[function].kind == HdlTokenKind::Identifier &&
            (tokens[function].text == "parameter" || tokens[function].text == "localparam")) {
            auto seg = function + 1;
            int depth = 0;
            for (auto k = seg; k < tokens.size(); ++k) {
                const auto& txt = tokens[k].text;
                if (depth == 0 && (txt == ";" || txt == ")")) {
                    // parse last assignment in seg..k
                    for (auto eq = seg; eq < k; ++eq) {
                        if (tokens[eq].text == "=" && eq > seg &&
                            tokens[eq - 1].kind == HdlTokenKind::Identifier) {
                            if (const auto val = evalConstExpr(eq + 1, k))
                                moduleParams[tokens[eq - 1].text] = *val;
                            break;
                        }
                    }
                    break;
                }
                if (depth == 0 && txt == ",") {
                    for (auto eq = seg; eq < k; ++eq) {
                        if (tokens[eq].text == "=" && eq > seg &&
                            tokens[eq - 1].kind == HdlTokenKind::Identifier) {
                            if (const auto val = evalConstExpr(eq + 1, k))
                                moduleParams[tokens[eq - 1].text] = *val;
                            break;
                        }
                    }
                    seg = k + 1;
                } else if (txt == "(" || txt == "[" || txt == "{") ++depth;
                else if (txt == ")" || txt == "]" || txt == "}") --depth;
            }
            continue;
        }
        if (tokens[function].text != "function" ||
            tokens[function].kind != HdlTokenKind::Identifier) continue;
        auto headerEnd = function + 1;
        int headerParenDepth = 0;
        while (headerEnd < tokens.size()) {
            if (tokens[headerEnd].text == "(") ++headerParenDepth;
            else if (tokens[headerEnd].text == ")" && headerParenDepth > 0) --headerParenDepth;
            else if (headerParenDepth == 0 &&
                     (tokens[headerEnd].text == ";" ||
                      tokens[headerEnd].text == "endfunction" ||
                      tokens[headerEnd].text == "endmodule")) break;
            ++headerEnd;
        }
        if (headerEnd == tokens.size() || tokens[headerEnd].text != ";") continue;
        auto end = headerEnd + 1;
        while (end < tokens.size() && tokens[end].text != "endfunction" &&
               tokens[end].text != "endmodule") ++end;
        if (end == tokens.size() || tokens[end].text != "endfunction") continue;
        bool unknownHeader = false;
        std::size_t returnWidth = 1;
        int returnRanges = 0;
        std::size_t name = headerEnd;
        std::size_t ansiOpen = headerEnd;
        std::size_t ansiClose = headerEnd;
        const auto isTypeQualifier = [](std::string_view s) {
            return s == "automatic" || s == "static" || s == "reg" ||
                   s == "logic" || s == "wire" || s == "bit" ||
                   s == "signed" || s == "unsigned";
        };
        for (auto i = function + 1; i < headerEnd; ++i) {
            if (tokens[i].text == "(") {
                int pDepth = 0;
                std::size_t close = headerEnd;
                for (auto k = i; k < headerEnd; ++k) {
                    if (tokens[k].text == "(") ++pDepth;
                    else if (tokens[k].text == ")" && --pDepth == 0) { close = k; break; }
                }
                if (close == headerEnd || ansiOpen != headerEnd) { unknownHeader = true; break; }
                ansiOpen = i;
                ansiClose = close;
                i = close;
                continue;
            }
            if (tokens[i].text == "[") {
                const auto parsed = parseRange(i, headerEnd);
                if (!parsed || ++returnRanges != 1) { unknownHeader = true; break; }
                returnWidth = parsed->first;
                i = parsed->second;
            } else if (tokens[i].kind == HdlTokenKind::Identifier &&
                       !isTypeQualifier(tokens[i].text)) {
                name = i;
            }
        }
        for (auto i = function + 1; i < name; ++i) {
            if (tokens[i].text == "[") {
                if (const auto parsed = parseRange(i, name)) {
                    i = parsed->second;
                    continue;
                }
            }
            if (tokens[i].kind != HdlTokenKind::Identifier) continue;
            if (!isTypeQualifier(tokens[i].text))
                unknownHeader = true;
        }
        if (unknownHeader || name == headerEnd) { function = end; continue; }
        const auto& functionName = tokens[name].text;
        std::map<std::string, std::size_t> inputWidths;
        bool macro = false;
        if (ansiOpen < ansiClose) {
            bool currentIsInput = true;
            std::size_t currentWidth = 1;
            bool currentWidthValid = true;
            auto segStart = ansiOpen + 1;
            int depth = 0;
            for (auto k = ansiOpen + 1; k <= ansiClose; ++k) {
                if (k < ansiClose && tokens[k].text == "`") { macro = true; break; }
                if (k < ansiClose) {
                    if (tokens[k].text == "(" || tokens[k].text == "[" || tokens[k].text == "{") {
                        ++depth;
                        continue;
                    }
                    if (tokens[k].text == ")" || tokens[k].text == "]" || tokens[k].text == "}") {
                        --depth;
                        continue;
                    }
                }
                if (k < ansiClose && (depth != 0 || tokens[k].text != ",")) continue;
                const auto segEnd = k;
                if (segStart < segEnd) {
                    auto cursor = segStart;
                    bool sawDirection = false;
                    bool sawTypeOrRange = false;
                    if (tokens[cursor].kind == HdlTokenKind::Identifier &&
                        (tokens[cursor].text == "input" || tokens[cursor].text == "output" ||
                         tokens[cursor].text == "inout" || tokens[cursor].text == "ref")) {
                        currentIsInput = (tokens[cursor].text == "input");
                        sawDirection = true;
                        ++cursor;
                    }
                    while (cursor < segEnd && tokens[cursor].kind == HdlTokenKind::Identifier &&
                           isTypeQualifier(tokens[cursor].text)) {
                        sawTypeOrRange = true;
                        ++cursor;
                    }
                    if (cursor < segEnd && tokens[cursor].text == "[") {
                        sawTypeOrRange = true;
                        if (const auto parsed = parseRange(cursor, segEnd)) {
                            currentWidth = parsed->first;
                            currentWidthValid = true;
                            cursor = parsed->second + 1;
                        } else {
                            currentWidthValid = false;
                            cursor = segEnd;
                        }
                    } else if (sawDirection || sawTypeOrRange) {
                        currentWidth = 1;
                        currentWidthValid = true;
                    }
                    if (currentIsInput && currentWidthValid && cursor < segEnd &&
                        tokens[cursor].kind == HdlTokenKind::Identifier) {
                        inputWidths[tokens[cursor].text] = currentWidth;
                    }
                }
                segStart = k + 1;
            }
        }
        for (auto i = headerEnd + 1; i < end && !macro; ++i) {
            if (tokens[i].text == "`") { macro = true; break; }
            if (tokens[i].text != "input" || tokens[i].kind != HdlTokenKind::Identifier) continue;
            auto statementEnd = i + 1;
            while (statementEnd < end && tokens[statementEnd].text != ";") ++statementEnd;
            if (statementEnd == end) break;
            auto cursor = i + 1;
            while (cursor < statementEnd && tokens[cursor].kind == HdlTokenKind::Identifier &&
                   isTypeQualifier(tokens[cursor].text)) ++cursor;
            std::size_t width = 1;
            if (cursor < statementEnd && tokens[cursor].text == "[") {
                const auto parsed = parseRange(cursor, statementEnd);
                if (!parsed) { i = statementEnd; continue; }
                width = parsed->first;
                cursor = parsed->second + 1;
            }
            for (; cursor < statementEnd; ++cursor) {
                if (tokens[cursor].kind == HdlTokenKind::Identifier &&
                    (cursor + 1 == statementEnd || tokens[cursor + 1].text == ","))
                    inputWidths[tokens[cursor].text] = width;
            }
            i = statementEnd;
        }
        if (macro) { function = end; continue; }
        std::function<std::optional<std::size_t>(std::size_t, std::size_t)> expressionWidth;
        expressionWidth = [&](std::size_t begin, std::size_t finish)
            -> std::optional<std::size_t> {
            while (finish > begin + 1 && tokens[begin].text == "(" &&
                   tokens[finish - 1].text == ")") {
                int depth = 0;
                bool enclosing = true;
                for (auto at = begin; at < finish; ++at) {
                    if (tokens[at].text == "(") ++depth;
                    else if (tokens[at].text == ")") --depth;
                    if (depth == 0 && at + 1 != finish) { enclosing = false; break; }
                    if (depth < 0) return {};
                }
                if (!enclosing || depth != 0) break;
                ++begin;
                --finish;
            }
            if (begin >= finish) return {};
            if (finish == begin + 1 && tokens[begin].kind == HdlTokenKind::Identifier) {
                const auto known = inputWidths.find(tokens[begin].text);
                return known == inputWidths.end() ? std::nullopt :
                    std::optional<std::size_t>{known->second};
            }
            if (tokens[begin].kind == HdlTokenKind::Identifier && begin + 3 < finish &&
                tokens[begin + 1].text == "[" && tokens[finish - 1].text == "]") {
                if (finish == begin + 4 && decimal(begin + 2)) return 1;
                if (finish == begin + 6 && tokens[begin + 3].text == ":") {
                    const auto left = decimal(begin + 2), right = decimal(begin + 4);
                    if (left && right)
                        return *left > *right ? *left - *right + 1 : *right - *left + 1;
                }
                return {};
            }
            int parens = 0, brackets = 0, braces = 0;
            for (auto at = finish; at > begin;) {
                --at;
                const auto& text = tokens[at].text;
                if (text == ")") ++parens;
                else if (text == "(") --parens;
                else if (text == "]") ++brackets;
                else if (text == "[") --brackets;
                else if (text == "}") ++braces;
                else if (text == "{") --braces;
                else if (parens == 0 && brackets == 0 && braces == 0 &&
                         (text == "+" || text == "-" || text == "*" ||
                          text == "/" || text == "%")) {
                    if (at == begin) break; // unary sign
                    const auto left = expressionWidth(begin, at);
                    const auto right = expressionWidth(at + 1, finish);
                    if (left && right) return std::max(*left, *right);
                    return {};
                }
                if (parens < 0 || brackets < 0 || braces < 0) return {};
            }
            if (finish > begin + 1 &&
                (tokens[begin].text == "+" || tokens[begin].text == "-" ||
                 tokens[begin].text == "~"))
                return expressionWidth(begin + 1, finish);
            return {};
        };
        for (auto i = headerEnd + 1; i + 2 < end; ++i) {
            if (tokens[i].text != functionName ||
                (tokens[i + 1].text != "=" && tokens[i + 1].text != "<=")) continue;
            auto rhsEnd = i + 2;
            while (rhsEnd < end && tokens[rhsEnd].text != ";") ++rhsEnd;
            if (rhsEnd == end) break;
            const auto rhsWidth = expressionWidth(i + 2, rhsEnd);
            // The native run compares the two independently inferred widths
            // with !=. Keep both mismatch directions for these known shapes.
            if (rhsWidth && *rhsWidth != returnWidth)
                found.push_back({i, returnWidth, *rhsWidth});
            i = rhsEnd;
        }
        function = end;
    }
    return found;
}

} // namespace fpga::analysis::detail
