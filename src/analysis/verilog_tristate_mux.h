#pragma once

#include "analysis/native_verilog_literal_states.h"
#include "parser/design_parser.h"

#include <cstddef>
#include <optional>
#include <utility>
#include <vector>

namespace fpga::analysis::detail {

struct VerilogTristateMux {
    std::size_t conditionBegin{}, question{}, colon{}, end{};
    bool explicitZData{};
};

// Native 180707090 selects $mux/$pmux and inspects A/B SigBits for encoded
// state 3, not arbitrary descendants of an AST assignment. This adapter
// preserves that operand boundary for a source-visible ternary. It is not
// the native lowering/connection graph: unresolved data expressions, aliases,
// nested cells, context sizing and subsequent folding still require review.
class VerilogTristateMuxParser {
public:
    explicit VerilogTristateMuxParser(const std::vector<parser::HdlToken>& tokens)
        : tokens_(tokens) {}

    [[nodiscard]] std::optional<VerilogTristateMux> parse(std::size_t begin,std::size_t end) const {
        if(begin>=end||end>tokens_.size())return std::nullopt;
        const auto range=ungroup(begin,end);
        begin=range.first;end=range.second;
        std::size_t question=end,colon=end;
        int round=0,square=0,brace=0,nested=0;
        for(auto at=begin;at<end;++at) {
            if(tokens_[at].kind!=parser::HdlTokenKind::Symbol)continue;
            const auto& text=tokens_[at].text;
            if(text=="(")++round;else if(text==")")--round;
            else if(text=="[")++square;else if(text=="]")--square;
            else if(text=="{")++brace;else if(text=="}")--brace;
            if(round<0||square<0||brace<0)return std::nullopt;
            if(round||square||brace)continue;
            // An assignment list is not one expression; never borrow another
            // target's data. Its complete lowering remains a separate task.
            if(text==","||text==";")return std::nullopt;
            if(text=="?") {
                if(question==end)question=at;
                else ++nested;
            } else if(text==":"&&question!=end&&colon==end) {
                if(nested>0)--nested;
                else colon=at;
            }
        }
        if(round||square||brace||question==end||colon==end||question==begin||
           question+1==colon||colon+1==end)return std::nullopt;
        const auto yes=dataMask(question+1,colon);
        const auto no=dataMask(colon+1,end);
        return VerilogTristateMux{begin,question,colon,end,
            (yes&&(*yes&2U))||(no&&(*no&2U))};
    }

    // Separate source fact, not proof that the native mux consumer selects a
    // direct constant connection. Retained for the documented internal-Z risk.
    [[nodiscard]] bool explicitZConnection(std::size_t begin,std::size_t end) const {
        if(begin>=end||end>tokens_.size())return false;
        const auto mask=dataMask(begin,end);
        return mask&&(*mask&2U);
    }

private:
    const std::vector<parser::HdlToken>& tokens_;

    std::pair<std::size_t,std::size_t> ungroup(std::size_t begin,std::size_t end) const {
        while(begin+1<end&&symbol(begin,"(")&&symbol(end-1,")")) {
            int depth=0;bool encloses=true;
            for(auto at=begin;at<end;++at) {
                if(symbol(at,"("))++depth;else if(symbol(at,")"))--depth;
                if(depth==0&&at+1<end){encloses=false;break;}
                if(depth<0){encloses=false;break;}
            }
            if(!encloses||depth!=0)break;
            ++begin;--end;
        }
        return {begin,end};
    }
    bool symbol(std::size_t at,const char* text) const {
        return tokens_[at].kind==parser::HdlTokenKind::Symbol&&tokens_[at].text==text;
    }
    std::optional<unsigned> dataMask(std::size_t begin,std::size_t end) const {
        const auto range=ungroup(begin,end);
        begin=range.first;end=range.second;
        if(begin+1!=end||tokens_[begin].kind!=parser::HdlTokenKind::Number)return std::nullopt;
        return nativeVerilogLiteralStates(tokens_[begin].text);
    }
};
}
