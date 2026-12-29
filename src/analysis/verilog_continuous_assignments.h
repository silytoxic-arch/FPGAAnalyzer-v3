#pragma once

#include "parser/design_parser.h"

#include <algorithm>
#include <cstddef>
#include <set>
#include <string_view>
#include <vector>

namespace fpga::analysis::detail {
struct VerilogContinuousAssignment {
    std::size_t begin{}, equal{}, end{}; // half-open, excluding comma/semicolon
};

// Native default LALR reduction 412 constructs AST_ASSIGN for each list item,
// and net declaration assignments (e.g. `wire x = expr;`) lower to identical
// continuous drivers in elaborated RTL. Variable initializers (`reg`/`logic`/
// `integer`/`parameter`/`localparam`) are strictly excluded so they are never
// mistaken for continuous drivers.
inline std::vector<VerilogContinuousAssignment> verilogContinuousAssignments(
    const std::vector<parser::HdlToken>& tokens,std::size_t begin,std::size_t end,
    std::string_view rawSource) {
    end=std::min(end,tokens.size());
    std::vector<VerilogContinuousAssignment> result;

    // Skip module header parameter/port lists up to the header-terminating ';'
    // so ANSI port declarations like `output wire q = ...` are not confused
    // with module-body statements, while still allowing direct body spans.
    std::size_t scanStart = begin;
    if (scanStart < end) {
        int hRound = 0;
        bool sawHeaderParen = false;
        for (std::size_t k = scanStart; k < end; ++k) {
            const auto& t = tokens[k].text;
            if (t == "(") { ++hRound; sawHeaderParen = true; }
            else if (t == ")") { if (hRound > 0) --hRound; }
            else if (t == ";" && hRound == 0) {
                if (sawHeaderParen) scanStart = k + 1;
                break;
            } else if (!sawHeaderParen && (t == "assign" || t == "always" || t == "always_comb" ||
                       t == "always_ff" || t == "wire" || t == "reg" || t == "logic")) {
                break;
            }
        }
    }

    static const std::set<std::string_view> kNetTypes{
        "wire", "tri", "tri0", "tri1", "wand", "wor", "triand", "trior", "uwire",
        "supply0", "supply1"
    };
    static const std::set<std::string_view> kNetQualifiers{
        "signed", "unsigned", "scalared", "vectored", "interconnect"
    };

    const auto isUnescapedWord = [&](std::size_t idx) {
        const auto& tok = tokens[idx];
        return tok.kind == parser::HdlTokenKind::Identifier &&
               tok.offset < rawSource.size() && rawSource[tok.offset] != '\\';
    };

    const auto skipBalancedLocal = [&](std::size_t open, std::string_view l, std::string_view r) -> std::size_t {
        if (open >= end || tokens[open].text != l) return end;
        int depth = 0;
        for (std::size_t k = open; k < end; ++k) {
            if (tokens[k].text == l) ++depth;
            else if (tokens[k].text == r && --depth == 0) return k + 1;
        }
        return end;
    };

    for(auto at=scanStart;at<end;++at) {
        const auto& token=tokens[at];
        if (!isUnescapedWord(at)) continue;

        if(token.text=="assign") {
            const auto checkpoint=result.size();
            auto segment=at+1;
            if(segment<end&&tokens[segment].kind==parser::HdlTokenKind::Symbol&&tokens[segment].text=="#") {
                ++segment;
                if(segment<end&&tokens[segment].kind==parser::HdlTokenKind::Symbol&&tokens[segment].text=="(") {
                    segment = skipBalancedLocal(segment, "(", ")");
                    if (segment >= end) break;
                } else if(segment<end&&(tokens[segment].kind==parser::HdlTokenKind::Number||
                                       tokens[segment].kind==parser::HdlTokenKind::Identifier))++segment;
                else break;
            }
            auto equal=end,cursor=segment;
            int round=0,square=0,brace=0;
            bool finished=false,valid=true;
            for(;cursor<end;++cursor) {
                const auto& t=tokens[cursor];
                if(t.kind!=parser::HdlTokenKind::Symbol)continue;
                if(t.text=="(")++round;else if(t.text==")")--round;
                else if(t.text=="[")++square;else if(t.text=="]")--square;
                else if(t.text=="{")++brace;else if(t.text=="}")--brace;
                if(round<0||square<0||brace<0){valid=false;break;}
                if(round||square||brace)continue;
                if(t.text=="="&&equal==end)equal=cursor;
                if(t.text!=","&&t.text!=";")continue;
                if(segment>=equal||equal+1>=cursor){valid=false;break;}
                result.push_back({segment,equal,cursor});
                if(t.text==";"){finished=true;break;}
                segment=cursor+1;equal=end;
            }
            if(!finished||!valid)result.resize(checkpoint);
            at=cursor<end?cursor:end;
            continue;
        }

        // Net declaration continuous assignment: `wire [msb:lsb] a = expr1, b = expr2;`
        if (kNetTypes.contains(token.text)) {
            // Ensure this net keyword is at a declaration start (not preceded by `input`/`inout`?
            // Note: `output wire y = expr;` IS a legal net declaration continuous assignment!)
            auto cursor = at + 1;
            // Skip optional drive strength `(strong0, strong1)`, signed/unsigned, ranges `[...]`, `#delay`
            while (cursor < end) {
                if (isUnescapedWord(cursor) && kNetQualifiers.contains(tokens[cursor].text)) {
                    ++cursor;
                    continue;
                }
                if (tokens[cursor].text == "[") {
                    const auto next = skipBalancedLocal(cursor, "[", "]");
                    if (next >= end) { cursor = end; break; }
                    cursor = next;
                    continue;
                }
                if (tokens[cursor].text == "(") {
                    const auto next = skipBalancedLocal(cursor, "(", ")");
                    if (next >= end) { cursor = end; break; }
                    cursor = next;
                    continue;
                }
                if (tokens[cursor].text == "#") {
                    ++cursor;
                    if (cursor < end && tokens[cursor].text == "(") {
                        const auto next = skipBalancedLocal(cursor, "(", ")");
                        if (next >= end) { cursor = end; break; }
                        cursor = next;
                    } else if (cursor < end) {
                        ++cursor;
                    }
                    continue;
                }
                break;
            }
            const auto checkpoint = result.size();
            auto segment = cursor;
            auto equal = end;
            int round = 0, square = 0, brace = 0;
            bool finished = false, valid = true;
            for (; cursor < end; ++cursor) {
                const auto& t = tokens[cursor];
                if (t.kind != parser::HdlTokenKind::Symbol) continue;
                if (t.text == "(") ++round; else if (t.text == ")") --round;
                else if (t.text == "[") ++square; else if (t.text == "]") --square;
                else if (t.text == "{") ++brace; else if (t.text == "}") --brace;
                if (round < 0 || square < 0 || brace < 0) { valid = false; break; }
                if (round || square || brace) continue;
                if (t.text == "=" && equal == end) { equal = cursor; continue; }
                if (t.text != "," && t.text != ";") continue;
                if (equal < cursor) {
                    // Only emit items that actually have `= expr` and a valid identifier LHS
                    if (segment < equal && equal + 1 < cursor &&
                        tokens[segment].kind == parser::HdlTokenKind::Identifier) {
                        result.push_back({segment, equal, cursor});
                    } else {
                        valid = false;
                        break;
                    }
                }
                if (t.text == ";") { finished = true; break; }
                segment = cursor + 1;
                equal = end;
            }
            if (!finished || !valid) result.resize(checkpoint);
            at = cursor < end ? cursor : end;
        }
    }
    return result;
}
}
