#pragma once

#include "parser/design_parser.h"

#include <algorithm>
#include <cstddef>
#include <string_view>
#include <vector>

namespace fpga::analysis::detail {
struct VerilogContinuousAssignment {
    std::size_t begin{}, equal{}, end{}; // half-open, excluding comma/semicolon
};

// Native default LALR reduction 412 constructs AST_ASSIGN for each list item.
// Split only punctuation tokens at statement depth zero, retaining each item's
// own LHS/RHS interval. Calls, selects and concatenations own their inner commas.
// This is a lexical range adapter, not complete procedural/generate elaboration.
inline std::vector<VerilogContinuousAssignment> verilogContinuousAssignments(
    const std::vector<parser::HdlToken>& tokens,std::size_t begin,std::size_t end,
    std::string_view rawSource) {
    end=std::min(end,tokens.size());
    std::vector<VerilogContinuousAssignment> result;
    for(auto at=begin;at<end;++at) {
        const auto& token=tokens[at];
        if(token.kind!=parser::HdlTokenKind::Identifier||token.text!="assign"||
           token.offset>=rawSource.size()||rawSource[token.offset]=='\\')continue;
        const auto checkpoint=result.size();
        auto segment=at+1;
        // Native assign_stmt accepts a delay prefix before its independent
        // assign_expr list. A delay's comma-separated tuple is not that list.
        if(segment<end&&tokens[segment].kind==parser::HdlTokenKind::Symbol&&tokens[segment].text=="#") {
            ++segment;
            if(segment<end&&tokens[segment].kind==parser::HdlTokenKind::Symbol&&tokens[segment].text=="(") {
                int depth=1;
                while(++segment<end&&depth) {
                    if(tokens[segment].kind!=parser::HdlTokenKind::Symbol)continue;
                    if(tokens[segment].text=="(")++depth;
                    else if(tokens[segment].text==")")--depth;
                }
                if(depth)break;
                // The loop advances once after the matching close.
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
        // Leave malformed recovery to the caller's parser; do not fabricate an
        // item from a later assign reached through an unterminated statement.
        at=cursor<end?cursor:end;
    }
    return result;
}
}
