#pragma once

#include "analysis/verilog_continuous_assignments.h"
#include "analysis/native_signal_map.h"
#include "analysis/native_verilog_literal_bits.h"
#include "analysis/native_multiplicative_bits.h"
#include "analysis/native_shift_bits.h"
#include "analysis/native_reduction_bits.h"
#include "analysis/native_comparison_bits.h"
#include "analysis/native_early_equality_bits.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace fpga::analysis::detail {
// Native SigBit pools distinguish wire identity and bit offset. These logical
// source indices preserve that identity for explicit constant selections;
// they are not a reconstruction of complete RTLIL lowering or range sizing.
class VerilogTristateEnableGraph {
public:
    using Index = std::function<std::optional<std::int64_t>(std::size_t,std::size_t)>;
    VerilogTristateEnableGraph(const std::vector<parser::HdlToken>& tokens,Index index,
                              std::set<std::string> scalars,std::map<std::string,std::pair<std::int64_t,std::int64_t>> ranges,
                              std::set<std::string> signedSignals={},std::set<std::string> opaqueConstantSources={})
        : tokens_(tokens),index_(std::move(index)),scalars_(std::move(scalars)),ranges_(std::move(ranges)),signedSignals_(std::move(signedSignals)),opaqueConstantSources_(std::move(opaqueConstantSources)) {}

    void add(const VerilogContinuousAssignment& item) {
        factsPrepared_=false;
        auto target=reference(item.begin,item.equal);
        if(symbol(item.begin,item.equal,"{"))
            if(const auto bits=connectionReference(item.begin,item.equal,0,true))target={*bits,item.equal};
        if(target.next!=item.equal||target.bits.empty())return;
        auto first=item.equal+1,last=item.end;
        bool inversion=false,logicalNot=false;
        unsigned inversionCount=0;
        for(;;) {
            while(symbol(first,last,"(")&&groupEnd(first,last,"(",")")==last){++first;--last;}
            if(symbol(first,last,"!")||symbol(first,last,"~")) {
                inversion=true;++inversionCount;logicalNot|=symbol(first,last,"!");++first;
            } else break;
        }
        // Native $not/$logic_not producer traversal follows A rather than
        // classifying the inversion itself as a nontransparent logic source.
        // Known scalar/selected sources and bounded declared A ranges enter
        // the worklist; complete context sizing and native grouping remain unproved.
        auto source=reference(first,last);
        if(symbol(first,last,"{")||(first<last&&tokens_[first].kind==parser::HdlTokenKind::Number))
            if(const auto bits=connectionReference(first,last,0))source={*bits,last};
        const bool direct=source.next==last&&!source.bits.empty();
        // A concatenated lvalue with a computed RHS needs full cell output
        // sizing/ownership. Only definite positional connections enter here.
        if(symbol(item.begin,item.equal,"{")&&(inversion||!direct))return;
        bool aliasWidthMismatch=false;
        if(direct&&!inversion) {
            // AST_ASSIGN -> 1808fde70 generates RHS with the LHS width,
            // then 1809ba570 truncates high positions or extends using RHS sign.
            // This adapter admits only direct references/literals/concatenations;
            // it does not infer widths of arbitrary computations or opaque calls.
            auto lhs=expanded(target.bits),rhs=expanded(source.bits);
            if(lhs&&rhs) {
                if(rhs->size()>lhs->size())rhs->resize(lhs->size());
                else if(rhs->size()<lhs->size()) {
                    if(const auto fill=extensionBit(first,last,*rhs))rhs->resize(lhs->size(),*fill);
                    else aliasWidthMismatch=true;
                }
                if(!aliasWidthMismatch){target.bits=*lhs;source.bits=*rhs;}
            }
        }
        bool logic=false;
        if(!direct)for(auto at=first;at<last;) {
            if(tokens_[at].kind==parser::HdlTokenKind::Identifier) {
                const auto ref=reference(at,last);at=ref.next>at?ref.next:at+1;
            } else {
                if(tokens_[at].kind==parser::HdlTokenKind::Symbol&&operators().contains(tokens_[at].text))logic=true;
                ++at;
            }
        }
        // A single logical-not writes the same known LHS SigSpec whether
        // spelled as a whole packed name or its complete explicit part select.
        // Expand its positions so the verified low output can reach A producers.
        // This does not decide high-output optimization or mixed unary chains.
        if(direct&&logicalNot&&inversionCount==1)
            if(const auto outputs=expanded(target.bits))target.bits=*outputs;
        std::shared_ptr<std::vector<Bit>> inverterInputs;
        if(inversion&&direct) {
            inverterInputs=std::make_shared<std::vector<Bit>>();
            for(const auto& input:source.bits) {
                const auto range=ranges_.find(input.name);
                if(!input.bit&&range!=ranges_.end()&&
                   std::abs(range->second.first-range->second.second)<4096) {
                    const auto step=range->second.first>=range->second.second?1:-1;
                    for(auto index=range->second.second;;index+=step) {
                        inverterInputs->push_back({input.name,index});
                        if(index==range->second.first)break;
                    }
                } else inverterInputs->push_back(input);
            }
        }
        // Native single-bit unsigned AND/OR join A and B; reduction cells
        // use all of A. Both replace Y on dominant S0/S1 in the first keepdc pass.
        // Admit direct reduction inputs or one binary operator with one-bit operands;
        // complete expression lowering and signed coercion remain unproved.
        const auto boolean=!inversion?dominantBoolean(first,last):std::optional<BooleanInputs>{};
        if(const auto group=vectorConstantGroup(item,target.bits)) {
            const bool existingScalar=group->outputs.size()==1&&
                (boolean||(inversionCount==1&&!logicalNot&&inverterInputs&&inverterInputs->size()==1));
            if(!existingScalar) {
                auto stored=std::make_shared<VectorConstantGroup>(*group);
                vectorGroups_.push_back(stored);
                if(stored->wholeTarget)vectorWholeGroups_[stored->outputs.front().name]=stored;
            }
        }
        for(std::size_t bit=0;bit<target.bits.size();++bit) {
            Node node{};node.source=item.begin;node.logic=logic;
            const auto& output=target.bits[bit];
            if(boolean&&target.bits.size()==1&&(output.bit||scalars_.contains(output.name)))node.booleanInputs=boolean;
            if(inversionCount==1&&!logicalNot&&inverterInputs&&inverterInputs->size()==1&&
               target.bits.size()==1&&(output.bit||scalars_.contains(output.name)))
                node.booleanInputs=BooleanInputs{*inverterInputs,false,true,true};
            if(inversion&&direct&&(output.bit||scalars_.contains(output.name))) {
                // All outputs of one inversion share its A-side input set.
                // Only the low logical-not dependency is admitted here; high
                // output optimization remains unresolved, not certified clear.
                if(!logicalNot||bit==0){node.inverterInputs=inverterInputs;node.singleLogicalNot=logicalNot&&inversionCount==1;}
            } else if(direct&&!aliasWidthMismatch&&target.bits.size()==source.bits.size()&&
               !(inversion&&logicalNot&&source.bits.size()>1)) {
                const auto& lhs=target.bits[bit];const auto& rhs=source.bits[bit];
                // Bare vectors need declared range/width propagation. A
                // scalar or explicit selected bit has no such ambiguity.
                const bool lhsSingle=lhs.bit.has_value()||scalars_.contains(lhs.name);
                const bool rhsSingle=rhs.bit.has_value()||scalars_.contains(rhs.name);
                if((lhsSingle&&rhsSingle)||(!lhs.bit&&!rhs.bit)) {
                    node.alias=rhs;
                    node.knownDirectConnection=!inversion&&lhsSingle&&rhsSingle;
                    if(lhsSingle&&rhsSingle)connections_.connect(lhs,rhs);
                }
            }
            const auto& key=target.bits[bit];
            if(nodes_.contains(key))ambiguous_.insert(key);
            nodes_[key]=std::move(node);
        }
    }

    [[nodiscard]] std::set<std::size_t> origins(std::size_t begin,std::size_t end) const {
        std::set<std::size_t> result;
        for(auto at=begin;at<end;) {
            if(tokens_[at].kind!=parser::HdlTokenKind::Identifier){++at;continue;}
            const auto value=reference(at,end);
            const auto bits=expanded(value.bits);
            for(const auto& bit:bits?*bits:value.bits)
                if(const auto source=origin(bit))result.insert(*source);
            at=value.next>at?value.next:at+1;
        }
        return result;
    }

private:
    struct Bit {
        std::string name;
        std::optional<std::int64_t> bit;
        bool operator<(const Bit& other)const{return std::tie(name,bit)<std::tie(other.name,other.bit);}
    };
    struct Reference {std::vector<Bit> bits;std::size_t next{};};
    struct BooleanInputs {std::vector<Bit> bits;bool dominantOne{};bool parity{};bool inverted{};};
    struct ConstantExpression {
        std::vector<Bit> bits;
        std::shared_ptr<const ConstantExpression> left,right;
        char operation{};std::string shift,reduction,logic,comparison;bool inverted{},sign{},fill{},literalOnly{};std::size_t width{};
    };
    struct VectorConstantGroup {
        std::vector<Bit> outputs,inputs;
        std::shared_ptr<const ConstantExpression> expression;
        bool wholeTarget{};std::size_t source{},width{};
    };
    struct Node {std::size_t source{};bool logic{};std::optional<Bit> alias;std::shared_ptr<const std::vector<Bit>> inverterInputs;bool singleLogicalNot{};bool knownDirectConnection{};std::optional<BooleanInputs> booleanInputs;};
    const std::vector<parser::HdlToken>& tokens_;
    Index index_;
    std::set<std::string> scalars_;
    std::map<std::string,std::pair<std::int64_t,std::int64_t>> ranges_;
    std::set<std::string> signedSignals_;
    std::set<std::string> opaqueConstantSources_;
    std::map<Bit,Node> nodes_;
    std::set<Bit> ambiguous_;
    std::vector<std::shared_ptr<const VectorConstantGroup>> vectorGroups_;
    std::map<std::string,std::shared_ptr<const VectorConstantGroup>> vectorWholeGroups_;
    mutable bool factsPrepared_{};
    mutable std::map<Bit,std::int64_t> constantFacts_;
    NativeSignalMap<Bit> connections_{[](const Bit& bit){return bit.name.empty();}};

    static const std::set<std::string>& operators() {
        static const std::set<std::string> value{"!","~","&","|","^","^~","~^","&&","||","+","-",
            "*","/","%","**","~&","~|","<<",">>","<<<",">>>","==","!=","===","!==","<",">","<=",">=","?"};
        return value;
    }
    bool symbol(std::size_t at,std::size_t end,const char* text)const {
        return at<end&&tokens_[at].kind==parser::HdlTokenKind::Symbol&&tokens_[at].text==text;
    }
    std::size_t groupEnd(std::size_t at,std::size_t end,const char* open,const char* close)const {
        int depth=0;
        for(;at<end;++at) {
            if(symbol(at,end,open))++depth;
            else if(symbol(at,end,close)&&--depth==0)return at+1;
        }
        return end;
    }
    Reference reference(std::size_t begin,std::size_t end)const {
        Reference result{{},begin};
        if(begin>=end||tokens_[begin].kind!=parser::HdlTokenKind::Identifier)return result;
        const auto name=tokens_[begin].text;
        auto at=begin+1;
        if(symbol(at,end,".")||symbol(at,end,"::")) {
            // A member suffix is not a local signal. Consume the complete
            // member/call/select chain without borrowing its subexpressions.
            while(at<end) {
                if(symbol(at,end,".")||symbol(at,end,"::")){++at;if(at<end)++at;}
                else if(symbol(at,end,"["))at=groupEnd(at,end,"[","]");
                else if(symbol(at,end,"("))at=groupEnd(at,end,"(",")");
                else break;
            }
            return {{},at};
        }
        if(symbol(at,end,"("))return {{},groupEnd(at,end,"(",")")};
        if(!symbol(at,end,"["))return {{{name,{}}},at};
        const auto close=groupEnd(at,end,"[","]");
        result.next=close;
        if(close<=at+2||!symbol(close-1,end,"]"))return result;
        auto colon=close-1;int round=0;
        for(auto i=at+1;i+1<close;++i) {
            if(symbol(i,end,"("))++round;else if(symbol(i,end,")"))--round;
            else if(round==0&&symbol(i,end,":")){colon=i;break;}
        }
        const auto left=index_(at+1,colon);
        const auto right=colon==close-1?left:index_(colon+1,close-1);
        if(left&&right&&*left>=-65535&&*left<=65535&&*right>=-65535&&*right<=65535&&
           (*left>*right?*left-*right:*right-*left)<4096) {
            const auto step=*left>=*right?1:-1;
            for(auto value=*right;;value+=step) {
                result.bits.push_back({name,value});
                if(value==*left)break;
            }
        }
        if(symbol(close,end,"[")||symbol(close,end,".")||symbol(close,end,"::")) {
            result.bits.clear();
            auto next=close;
            while(next<end) {
                if(symbol(next,end,"["))next=groupEnd(next,end,"[","]");
                else if(symbol(next,end,".")||symbol(next,end,"::")){++next;if(next<end)++next;}
                else if(symbol(next,end,"("))next=groupEnd(next,end,"(",")");
                else break;
            }
            result.next=next;
        }
        return result;
    }
    std::optional<std::vector<Bit>> connectionReference(std::size_t begin,std::size_t end,unsigned depth,bool target=false)const {
        if(depth>32||begin>=end)return {};
        while(symbol(begin,end,"(")&&groupEnd(begin,end,"(",")")==end){++begin;--end;}
        if(begin>=end)return {};
        if(!target&&begin+1==end&&tokens_[begin].kind==parser::HdlTokenKind::Number) {
            const auto value=nativeVerilogLiteralBits(tokens_[begin].text);
            if(!value)return {};
            std::vector<Bit> bits;
            for(const auto state:value->bits)bits.push_back({"",state});
            return bits;
        }
        if(!symbol(begin,end,"{")) {
            const auto ref=reference(begin,end);
            if(ref.next!=end||ref.bits.empty())return {};
            return expanded(ref.bits);
        }
        if(!symbol(end-1,end,"}")||groupEnd(begin,end,"{","}")!=end)return {};
        if(!target)for(auto at=begin+1;at<end-1;++at)if(symbol(at,end,"{")) {
            if(groupEnd(at,end,"{","}")!=end-1)break;
            const auto count=index_(begin+1,at);
            const auto part=connectionReference(at,end-1,depth+1);
            if(!count||*count<=0||!part||part->empty()||*count>4096/static_cast<std::int64_t>(part->size()))break;
            std::vector<Bit> bits;
            for(std::int64_t repeat=0;repeat<*count;++repeat)bits.insert(bits.end(),part->begin(),part->end());
            return bits;
        }
        std::vector<std::vector<Bit>> parts;
        auto first=begin+1;int round=0,square=0,brace=0;
        for(auto at=first;at<end;++at) {
            if(at==end-1||(round==0&&square==0&&brace==0&&symbol(at,end,","))) {
                const auto part=connectionReference(first,at,depth+1,target);
                if(!part||part->empty())return {};
                parts.push_back(*part);first=at+1;continue;
            }
            if(symbol(at,end,"("))++round;else if(symbol(at,end,")"))--round;
            else if(symbol(at,end,"["))++square;else if(symbol(at,end,"]"))--square;
            else if(symbol(at,end,"{"))++brace;else if(symbol(at,end,"}"))--brace;
            if(round<0||square<0||brace<0)return {};
        }
        if(round||square||brace)return {};
        std::vector<Bit> bits;
        // Verilog concatenation's rightmost operand supplies the low positions.
        for(auto it=parts.rbegin();it!=parts.rend();++it) {
            if(bits.size()+it->size()>4096)return {};
            bits.insert(bits.end(),it->begin(),it->end());
        }
        return bits;
    }
    std::optional<Bit> extensionBit(std::size_t begin,std::size_t end,const std::vector<Bit>& bits)const {
        if(bits.empty())return {};
        while(symbol(begin,end,"(")&&groupEnd(begin,end,"(",")")==end){++begin;--end;}
        if(begin>=end)return {};
        const Bit zero{"",0};
        if(begin+1==end&&tokens_[begin].kind==parser::HdlTokenKind::Number) {
            const auto value=nativeVerilogLiteralBits(tokens_[begin].text);
            if(!value)return {};
            // A standalone unbased fill is expanded by the literal +0xac
            // RTL generation path before the final assignment resize.
            return value->signedValue||value->unbasedFill?bits.back():zero;
        }
        // Native CONCAT/REPLICATE generate unsigned results even with signed children.
        if(symbol(begin,end,"{"))return zero;
        const auto ref=reference(begin,end);
        if(ref.next!=end||ref.bits.empty())return {};
        if(begin+1!=end)return zero; // bit/part selection is unsigned
        if(!ranges_.contains(tokens_[begin].text)&&!scalars_.contains(tokens_[begin].text))return {};
        return signedSignals_.contains(tokens_[begin].text)?bits.back():zero;
    }
    std::optional<std::vector<Bit>> expanded(const std::vector<Bit>& bits)const {
        std::vector<Bit> result;
        for(const auto& bit:bits) {
            if(bit.bit||scalars_.contains(bit.name)){result.push_back(bit);continue;}
            const auto range=ranges_.find(bit.name);
            if(range==ranges_.end()||std::abs(range->second.first-range->second.second)>=4096)return {};
            const auto step=range->second.first>=range->second.second?1:-1;
            for(auto index=range->second.second;;index+=step) {
                result.push_back({bit.name,index});
                if(index==range->second.first)break;
            }
        }
        return result;
    }
    std::optional<bool> connectionSigned(std::size_t begin,std::size_t end)const {
        while(symbol(begin,end,"(")&&groupEnd(begin,end,"(",")")==end){++begin;--end;}
        if(begin>=end)return {};
        if(symbol(begin,end,"{"))return false; // concatenation is unsigned
        if(begin+1==end&&tokens_[begin].kind==parser::HdlTokenKind::Number) {
            const auto literal=nativeVerilogLiteralBits(tokens_[begin].text);
            if(!literal)return {};
            return literal->signedValue;
        }
        const auto ref=reference(begin,end);
        if(ref.next!=end||ref.bits.empty())return {};
        if(begin+1!=end) {
            for(const auto& bit:ref.bits)if(!ranges_.contains(bit.name))return {};
            return false; // known packed selection is unsigned
        }
        if(!ranges_.contains(tokens_[begin].text))return {};
        return signedSignals_.contains(tokens_[begin].text);
    }
    std::shared_ptr<const ConstantExpression> constantExpression(std::size_t begin,std::size_t end,
        unsigned depth,std::size_t& nodes,std::vector<Bit>& inputs)const {
        if(depth>32||++nodes>128||begin>=end)return {};
        while(symbol(begin,end,"(")&&groupEnd(begin,end,"(",")")==end) {
            if(!symbol(end-1,end,")"))return {};
            ++begin;--end;
        }
        if(begin>=end)return {};
        auto result=std::make_shared<ConstantExpression>();
        std::optional<std::size_t> split;unsigned precedence=11;
        // Rightmost operator of the lowest precedence gives left associativity.
        // Groups/selectors/concatenations are opaque to this top-level scan.
        for(auto at=begin;at<end;++at) {
            if(tokens_[at].kind!=parser::HdlTokenKind::Symbol)continue;
            const auto& text=tokens_[at].text;
            if(text=="("||text=="["||text=="{") {
                const auto close=groupEnd(at,end,text.c_str(),text=="("?")":text=="["?"]":"}");
                if(close<=at||close>end||!symbol(close-1,end,text=="("?")":text=="["?"]":"}"))return {};
                at=close-1;continue;
            }
            const bool prefix=at==begin||(tokens_[at-1].kind==parser::HdlTokenKind::Symbol&&
                operators().contains(tokens_[at-1].text));
            if(prefix&&(text=="+"||text=="-"||text=="&"||text=="|"||text=="^"||text=="~^"||text=="^~"))continue;
            const auto rank=text=="||"?1U:text=="&&"?2U:text=="|"?3U:
                (text=="^"||text=="~^"||text=="^~")?4U:text=="&"?5U:
                (text=="=="||text=="!="||text=="==="||text=="!==")?6U:
                (text=="<"||text=="<="||text==">"||text==">=")?7U:
                (text=="<<"||text==">>"||text=="<<<"||text==">>>")?8U:
                (text=="+"||text=="-")?9U:(text=="*"||text=="/"||text=="%")?10U:11U;
            if(rank<11&&rank<=precedence){precedence=rank;split=at;}
        }
        if(split) {
            if(*split==begin||*split+1==end)return {};
            result->left=constantExpression(begin,*split,depth+1,nodes,inputs);
            result->right=constantExpression(*split+1,end,depth+1,nodes,inputs);
            if(!result->left||!result->right)return {};
            result->literalOnly=result->left->literalOnly&&result->right->literalOnly;
            result->operation=tokens_[*split].text[0];
            result->inverted=symbol(*split,end,"^~")||symbol(*split,end,"~^");
            if(result->inverted)result->operation='^';
            const auto& operation=tokens_[*split].text;
            if(operation=="<<"||operation==">>"||operation=="<<<"||operation==">>>")result->shift=operation;
            result->sign=result->left->sign&&(result->shift.empty()?result->right->sign:true);
            result->width=result->shift.empty()?std::max(result->left->width,result->right->width):result->left->width;
            if(operation=="&&"||operation=="||") {
                result->logic=operation;result->sign=false;result->width=1;
            }
            if(operation=="=="||operation=="!="||operation=="==="||operation=="!=="||operation=="<"||operation=="<="||operation==">"||operation==">=") {
                result->comparison=operation;result->sign=false;result->width=1;
            }
        } else if(symbol(begin,end,"~")||symbol(begin,end,"+")||symbol(begin,end,"-")||
                  symbol(begin,end,"!")||symbol(begin,end,"&")||symbol(begin,end,"~&")||
                  symbol(begin,end,"|")||symbol(begin,end,"~|")||symbol(begin,end,"^")||
                  symbol(begin,end,"~^")||symbol(begin,end,"^~")) {
            // A unary operator consumes a primary; unverified bare chains do
            // not borrow facts. Explicitly grouped nested expressions are valid.
            if(begin+1<end&&tokens_[begin+1].kind==parser::HdlTokenKind::Symbol) {
                const auto& next=tokens_[begin+1].text;
                if(next=="~"||next=="+"||next=="-"||next=="!"||next=="&"||next=="~&"||
                   next=="|"||next=="~|"||next=="^"||next=="~^"||next=="^~")return {};
            }
            result->left=constantExpression(begin+1,end,depth+1,nodes,inputs);
            if(!result->left)return {};
            result->literalOnly=result->left->literalOnly;
            result->operation=tokens_[begin].text[0];
            result->sign=result->left->sign;result->width=result->left->width;
            const auto& operation=tokens_[begin].text;
            if(operation!="~"&&operation!="+"&&operation!="-") {
                result->reduction=operation;result->sign=false;result->width=1;
            }
        } else {
            const auto sign=connectionSigned(begin,end);
            const auto bits=connectionReference(begin,end,0);
            if(!sign||!bits||bits->empty()||bits->size()>4096||inputs.size()+bits->size()>16384)return {};
            result->bits=*bits;result->sign=*sign;result->width=bits->size();
            result->literalOnly=std::all_of(bits->begin(),bits->end(),[](const Bit& bit){return bit.name.empty();});
            if(begin+1==end&&tokens_[begin].kind==parser::HdlTokenKind::Number) {
                const auto literal=nativeVerilogLiteralBits(tokens_[begin].text);
                result->fill=literal&&literal->unbasedFill;
            }
            inputs.insert(inputs.end(),bits->begin(),bits->end());
        }
        return result;
    }
    std::optional<VectorConstantGroup> vectorConstantGroup(const VerilogContinuousAssignment& item,
        const std::vector<Bit>& target)const {
        if(symbol(item.begin,item.equal,"{"))return {};
        const auto outputs=expanded(target);
        if(!outputs||outputs->empty()||outputs->size()>4096)return {};
        VectorConstantGroup group;group.outputs=*outputs;group.source=item.begin;
        group.wholeTarget=target.size()==1&&!target.front().bit;
        std::size_t nodes=0;
        group.expression=constantExpression(item.equal+1,item.end,0,nodes,group.inputs);
        if(!group.expression||!group.expression->operation)return {};
        // AST_ASSIGN seeds RHS width with its LHS width. The native recursive
        // detector maximizes it over all context-determined unary/bitwise leaves.
        group.width=std::max(group.outputs.size(),group.expression->width);
        return group;
    }
    bool vectorOutputAllowed(const VectorConstantGroup& group)const {
        const auto& name=group.outputs.front().name;
        if(opaqueConstantSources_.contains(name))return false;
        const auto whole=nodes_.find({name,{}});
        if(group.wholeTarget) {
            if(whole==nodes_.end()||whole->second.source!=group.source||ambiguous_.contains(whole->first))return false;
            const auto selected=nodes_.upper_bound({name,{}});
            return selected==nodes_.end()||selected->first.name!=name;
        }
        if(whole!=nodes_.end())return false;
        for(const auto& output:group.outputs) {
            const auto found=nodes_.find(output);
            if(found==nodes_.end()||found->second.source!=group.source||ambiguous_.contains(output))return false;
        }
        return true;
    }
    std::optional<BooleanInputs> dominantBoolean(std::size_t begin,std::size_t end)const {
        if(symbol(begin,end,"^")||symbol(begin,end,"^~")||symbol(begin,end,"~^")) {
            const auto inputs=connectionReference(begin+1,end,0);
            if(inputs&&!inputs->empty())return BooleanInputs{*inputs,false,true,!symbol(begin,end,"^")};
            return {};
        }
        if(symbol(begin,end,"&")||symbol(begin,end,"|")) {
            const auto inputs=connectionReference(begin+1,end,0);
            if(inputs&&!inputs->empty())return BooleanInputs{*inputs,symbol(begin,end,"|")};
            return {};
        }
        // Both operands must be complete direct connections. Searching for a
        // token alone would incorrectly fold ternaries and mixed precedence.
        for(auto at=begin;at<end;++at)if(symbol(at,end,"&&")||symbol(at,end,"||")||symbol(at,end,"&")||symbol(at,end,"|")||symbol(at,end,"^")||symbol(at,end,"^~")||symbol(at,end,"~^")) {
            const auto operand=[this](std::size_t first,std::size_t last)->std::optional<Bit> {
                while(symbol(first,last,"(")&&groupEnd(first,last,"(",")")==last){++first;--last;}
                const auto bits=connectionReference(first,last,0);
                if(!bits||bits->size()!=1)return {};
                if(!bits->front().name.empty()&&!ranges_.contains(bits->front().name))return {};
                if(first+1==last) {
                    if(tokens_[first].kind==parser::HdlTokenKind::Number) {
                        const auto literal=nativeVerilogLiteralBits(tokens_[first].text);
                        if(!literal||literal->signedValue||literal->unbasedFill)return {};
                    } else if(signedSignals_.contains(tokens_[first].text))return {};
                }
                return bits->front();
            };
            const auto left=operand(begin,at),right=operand(at+1,end);
            if(left&&right)return BooleanInputs{{*left,*right},symbol(at,end,"||")||symbol(at,end,"|"),
                symbol(at,end,"^")||symbol(at,end,"^~")||symbol(at,end,"~^"),symbol(at,end,"^~")||symbol(at,end,"~^")};
        }
        return {};
    }
    std::optional<Bit> directTerminal(Bit key)const {
        // Resolve independent direct aliases only. A shared constant pool is
        // not evidence that this source has an independently known driver.
        const auto normalized=[this](Bit bit) {
            const auto range=ranges_.find(bit.name);
            if(!bit.bit&&scalars_.contains(bit.name)&&range!=ranges_.end())bit.bit=range->second.second;
            return bit;
        };
        std::set<Bit> visited;
        while(visited.insert(key).second) {
            if(key.name.empty())return key;
            // Explicit source selectors do not establish packed bit geometry.
            // Unknown types must not lend a constant through an alias chain.
            if(!ranges_.contains(key.name)||ambiguous_.contains(key))return {};
            auto found=nodes_.find(key);
            const auto whole=nodes_.find({key.name,{}});
            if(key.bit&&whole!=nodes_.end()) {
                if(found!=nodes_.end()||ambiguous_.contains(whole->first))return {};
                if(!scalars_.contains(key.name)) {
                    const auto vector=vectorWholeGroups_.find(key.name);
                    if(vector==vectorWholeGroups_.end()||!vectorOutputAllowed(*vector->second))return {};
                    const auto range=ranges_.find(key.name);
                    if(range==ranges_.end()||*key.bit<std::min(range->second.first,range->second.second)||
                       *key.bit>std::max(range->second.first,range->second.second))return {};
                    return key; // only a complete vector group may establish a fact
                }
                const auto range=ranges_.find(key.name);
                if(range==ranges_.end()||*key.bit!=range->second.second)return {};
                found=whole;
            } else if(!key.bit) {
                const auto selected=nodes_.upper_bound({key.name,{}});
                if(selected!=nodes_.end()&&selected->first.name==key.name)return {};
            }
            if(opaqueConstantSources_.contains(key.name)&&found!=nodes_.end())return {};
            if(found==nodes_.end()||!found->second.knownDirectConnection||!found->second.alias)return normalized(key);
            key=*found->second.alias;
        }
        return {};
    }
    void prepareConstantFacts()const {
        if(factsPrepared_)return;
        factsPrepared_=true;constantFacts_.clear();
        std::map<Bit,const Node*> candidates;
        std::map<Bit,std::shared_ptr<const VectorConstantGroup>> vectorCandidates;
        std::map<Bit,std::vector<Bit>> consumers;
        std::deque<Bit> pending;
        std::set<Bit> queued;
        for(const auto& [key,node]:nodes_) {
            if(!node.booleanInputs&&!node.singleLogicalNot)continue;
            if(opaqueConstantSources_.contains(key.name))continue;
            const auto terminal=directTerminal(key);
            if(!terminal||terminal->name.empty())continue;
            candidates.emplace(*terminal,&node);pending.push_back(*terminal);queued.insert(*terminal);
            const auto& inputs=node.booleanInputs?node.booleanInputs->bits:*node.inverterInputs;
            for(const auto& input:inputs)if(const auto dependency=directTerminal(input))
                if(!dependency->name.empty())consumers[*dependency].push_back(*terminal);
        }
        for(const auto& group:vectorGroups_) {
            if(!vectorOutputAllowed(*group))continue;
            const auto key=directTerminal(group->outputs.front());
            if(!key||key->name.empty())continue;
            // A complete wide logical-not group also owns its zero high bits.
            // Replace any legacy low-bit-only candidate for that same output.
            candidates.erase(*key);
            vectorCandidates.emplace(*key,group);pending.push_back(*key);queued.insert(*key);
            for(const auto& input:group->inputs)if(const auto dependency=directTerminal(input))
                if(!dependency->name.empty())consumers[*dependency].push_back(*key);
        }
        const auto read=[this](const Bit& bit)->std::optional<std::int64_t> {
            const auto terminal=directTerminal(bit);
            if(!terminal)return {};
            if(terminal->name.empty()) {
                if(terminal->bit&&*terminal->bit>=0&&*terminal->bit<=4)return terminal->bit;
                return {};
            }
            const auto found=constantFacts_.find(*terminal);
            if(found!=constantFacts_.end())return found->second;
            return {};
        };
        const auto publish=[&](const Bit& output,std::int64_t value) {
            constantFacts_.emplace(output,value);
            const auto users=consumers.find(output);
            if(users!=consumers.end())for(const auto& user:users->second)
                if(!constantFacts_.contains(user)&&queued.insert(user).second)pending.push_back(user);
        };
        // Monotone worklist: only proven constant states are added. An unresolved
        // cycle supplies no guessed seed, and dependents wake on new facts.
        while(!pending.empty()) {
            const auto key=pending.front();pending.pop_front();queued.erase(key);
            if(constantFacts_.contains(key))continue;
            const auto vector=vectorCandidates.find(key);
            if(vector!=vectorCandidates.end()) {
                const auto& group=*vector->second;
                const auto earlyDirectEquality=[&](const ConstantExpression& expression,std::size_t resultWidth)
                    ->std::optional<std::vector<std::int64_t>> {
                    if(expression.literalOnly||!expression.left||!expression.right||
                       expression.left->operation||expression.right->operation)return {};
                    const auto& op=expression.comparison;
                    if(op!="=="&&op!="!="&&op!="==="&&op!="!==")return {};
                    const auto width=std::max(expression.left->width,expression.right->width);
                    const bool sign=expression.left->sign&&expression.right->sign;
                    const std::set<Bit> outputs(group.outputs.begin(),group.outputs.end());
                    const auto canonical=[&](const ConstantExpression& input)->std::optional<std::vector<Bit>> {
                        auto bits=input.bits;if(bits.empty())return {};
                        bits.resize(width,input.fill||sign?bits.back():Bit{"",0});
                        for(auto& bit:bits) {
                            const auto terminal=directTerminal(bit);
                            if(!terminal||outputs.contains(*terminal))return {}; // no feedback seed
                            const auto value=read(bit);bit=value?Bit{"",*value}:*terminal;
                            if(bit.name.empty()&&bit.bit==4)return {}; // source Sa mode unclosed
                        }
                        return bits;
                    };
                    const auto left=canonical(*expression.left),right=canonical(*expression.right);
                    if(!left||!right)return {};
                    return nativeEarlyEqualityBits(*left,*right,op,resultWidth,
                        [](const Bit& a,const Bit& b){return a.name==b.name&&a.bit==b.bit;},
                        [](const Bit& bit)->std::optional<bool>{
                            if(bit.name.empty()&&bit.bit&&*bit.bit>=0&&*bit.bit<2)return *bit.bit==1;
                            return {};
                        });
                };
                const auto evaluate=[&](const auto& self,const ConstantExpression& expression,std::size_t width,bool sign)->std::vector<std::int64_t> {
                    if(!expression.operation) {
                        std::vector<std::int64_t> result;result.reserve(width);
                        for(const auto& input:expression.bits) {
                            const auto value=read(input);if(!value)return {};
                            result.push_back(*value);
                        }
                        const auto fill=expression.fill||sign?result.back():0;
                        result.resize(width,fill);return result;
                    }
                    if(!expression.comparison.empty()) {
                        if(auto early=earlyDirectEquality(expression,width))return std::move(*early);
                        // Comparison inputs share one detected width/sign context;
                        // outer result sizing cannot resize their arithmetic.
                        const bool caseEquality=expression.comparison=="==="||expression.comparison=="!==";
                        const auto inputWidth=std::max(expression.left->width,expression.right->width);
                        const bool inputSign=expression.left->sign&&expression.right->sign;
                        const auto left=self(self,*expression.left,inputWidth,inputSign);
                        const auto right=self(self,*expression.right,inputWidth,inputSign);
                        // Sa=4 versus source Z normalization remains unclosed.
                        // Do not publish a binary fact from that ambiguous input.
                        if(caseEquality&&(std::find(left.begin(),left.end(),4)!=left.end()||
                                          std::find(right.begin(),right.end(),4)!=right.end()))return {};
                        if(!expression.literalOnly&&
                           (caseEquality||expression.comparison=="=="||expression.comparison=="!=")) {
                            const bool sa=std::find(left.begin(),left.end(),4)!=left.end()||
                                          std::find(right.begin(),right.end(),4)!=right.end();
                            if(!sa)if(auto early=nativeEarlyEqualityBits(left,right,expression.comparison,width,
                                [](auto a,auto b){return a==b;},
                                [](auto state)->std::optional<bool>{
                                    if(state>=0&&state<2)return state==1;
                                    return {};
                                }))return std::move(*early);
                            // Other named case-equality outcomes require the later worker phase.
                            if(caseEquality)return {};
                        }
                        auto value=nativeComparisonBits(left,right,expression.comparison,inputSign,width);
                        return value?std::move(*value):std::vector<std::int64_t>{};
                    }
                    if(!expression.logic.empty()) {
                        const auto left=self(self,*expression.left,expression.left->width,expression.left->sign);
                        const auto right=self(self,*expression.right,expression.right->width,expression.right->sign);
                        auto value=nativeLogicalBits(left,right,expression.logic,width);
                        return value?std::move(*value):std::vector<std::int64_t>{};
                    }
                    if(!expression.reduction.empty()) {
                        const auto input=self(self,*expression.left,expression.left->width,expression.left->sign);
                        auto value=nativeReductionBits(input,expression.reduction,width);
                        return value?std::move(*value):std::vector<std::int64_t>{};
                    }
                    auto left=self(self,*expression.left,width,sign);
                    if(left.empty())return {};
                    if(expression.operation=='+'&&!expression.right)return left;
                    if(expression.operation=='-'&&!expression.right) {
                        // Check the entire contextual input before final LHS
                        // truncation; a masked X in a child is already resolved.
                        if(std::any_of(left.begin(),left.end(),[](auto state){return state>1;}))
                            return std::vector<std::int64_t>(width,2);
                        std::int64_t carry=1;
                        for(auto& state:left){const auto original=state;state=(1-state)^carry;carry=original==0?carry:0;}
                        return left;
                    }
                    if(expression.operation=='~') {
                        for(auto& state:left)state=state==0?1:state==1?0:2;
                        return left;
                    }
                    // Shift B is a self-determined context island; its width
                    // and sign never leak into the surrounding data expression.
                    const auto right=expression.shift.empty()?self(self,*expression.right,width,sign):
                        self(self,*expression.right,expression.right->width,expression.right->sign);
                    if(right.empty())return {};
                    if(!expression.shift.empty()) {
                        auto value=nativeShiftBits(left,right,expression.shift,sign);
                        return value?std::move(*value):std::vector<std::int64_t>{};
                    }
                    if(expression.operation=='*'||expression.operation=='/'||expression.operation=='%') {
                        auto value=nativeMultiplicativeBits(left,right,expression.operation,sign);
                        return value?std::move(*value):std::vector<std::int64_t>{};
                    }
                    if(expression.operation=='+'||expression.operation=='-') {
                        const auto nonbinary=[](auto state){return state>1;};
                        if(std::any_of(left.begin(),left.end(),nonbinary)||
                           std::any_of(right.begin(),right.end(),nonbinary))
                            return std::vector<std::int64_t>(width,2);
                        const bool subtract=expression.operation=='-';
                        std::int64_t carry=subtract?1:0;
                        for(std::size_t bit=0;bit<width;++bit) {
                            const auto total=left[bit]+(subtract?1-right[bit]:right[bit])+carry;
                            left[bit]=total&1;carry=total>>1;
                        }
                        return left;
                    }
                    for(std::size_t bit=0;bit<width;++bit) {
                        const auto a=left[bit],b=right[bit];
                        left[bit]=expression.operation=='&'?(a==0||b==0?0:a==1&&b==1?1:2):
                            expression.operation=='|'?(a==1||b==1?1:a==0&&b==0?0:2):
                            a<2&&b<2?(a^b)^expression.inverted:2;
                    }
                    return left;
                };
                const auto values=evaluate(evaluate,*group.expression,group.width,group.expression->sign);
                if(values.size()<group.outputs.size())continue;
                for(std::size_t bit=0;bit<group.outputs.size();++bit)
                    if(const auto output=directTerminal(group.outputs[bit]))publish(*output,values[bit]);
                continue;
            }
            const auto& node=*candidates.at(key);
            const auto& inputs=node.booleanInputs?node.booleanInputs->bits:*node.inverterInputs;
            const auto dominant=node.booleanInputs?(node.booleanInputs->dominantOne?1:0):1;
            bool allKnown=!inputs.empty(),hasDominant=false,hasNonBinary=false;
            std::int64_t parityValue=0;
            for(const auto& input:inputs) {
                const auto value=read(input);
                if(!value)allKnown=false;
                else if(*value==dominant)hasDominant=true;
                else if(*value>1)hasNonBinary=true;
                if(value&&*value<=1)parityValue^=*value;
            }
            // Partial logical-not compression is behind native -fine.
            // Default opt_expr -keepdc can fold it only with fully constant A.
            const bool parity=node.booleanInputs&&node.booleanInputs->parity;
            if(!allKnown&&(parity||!node.booleanInputs||!hasDominant))continue;
            const auto result=parity?(hasNonBinary?2:parityValue^node.booleanInputs->inverted):hasDominant?(node.booleanInputs?dominant:0):
                (hasNonBinary?2:(node.booleanInputs?1-dominant:1));
            publish(key,result);
        }
    }
    std::optional<Bit> effectiveTerminal(const Bit& key)const {
        prepareConstantFacts();
        auto terminal=directTerminal(key);
        if(terminal&&!terminal->name.empty()) {
            const auto found=constantFacts_.find(*terminal);
            if(found!=constantFacts_.end())return Bit{"",found->second};
            // Do not broaden origin traversal of unresolved whole vector cells.
            if(terminal->bit&&!scalars_.contains(terminal->name)&&vectorWholeGroups_.contains(terminal->name)&&
               nodes_.contains({terminal->name,{}}))return {};
        }
        return terminal;
    }
    bool definiteValue(const Bit& key,std::int64_t state)const {
        const auto terminal=effectiveTerminal(key);
        return terminal&&terminal->name.empty()&&terminal->bit==state;
    }
    std::optional<Bit> neutralBoolean(const BooleanInputs& inputs)const {
        std::set<Bit> remaining;
        const auto neutral=inputs.dominantOne?0:1;
        for(const auto& bit:inputs.bits) {
            const auto terminal=effectiveTerminal(bit);
            if(!terminal)return {};
            if(terminal->name.empty()) {
                if(terminal->bit!=neutral)return {}; // includes X/Z/Sa
            } else remaining.insert(*terminal);
        }
        if(remaining.size()==1)return *remaining.begin();
        return {};
    }
    std::optional<std::size_t> origin(Bit root)const {
        std::set<Bit> visited;
        std::vector<Bit> pending{std::move(root)};
        while(!pending.empty()) {
            auto key=std::move(pending.back());pending.pop_back();
            if(ambiguous_.contains(key))continue;
            if(const auto value=effectiveTerminal(key);value&&value->name.empty()&&
               (value->bit==0||value->bit==1||value->bit==2))continue;
            key=connections_.representative(key);
            if(!visited.insert(key).second||ambiguous_.contains(key))continue;
            bool conflict=false;
            for(const auto& bad:ambiguous_) {
                const auto mapped=connections_.representative(bad);
                if(mapped.name==key.name&&mapped.bit==key.bit){conflict=true;break;}
            }
            if(conflict)continue;
            auto found=nodes_.find(key);
            const auto whole=nodes_.find({key.name,{}});
            if(key.bit&&whole!=nodes_.end()) {
                if(found!=nodes_.end()||ambiguous_.contains(whole->first))continue;
                const auto range=ranges_.find(key.name);
                if(range==ranges_.end()||*key.bit<std::min(range->second.first,range->second.second)||
                   *key.bit>std::max(range->second.first,range->second.second))continue;
                found=whole;
                if(!found->second.logic&&!scalars_.contains(key.name))continue;
            } else if(!key.bit) {
                const auto selected=nodes_.upper_bound({key.name,{}});
                if(selected!=nodes_.end()&&selected->first.name==key.name)continue;
            }
            if(found==nodes_.end())continue;
            if(const auto value=effectiveTerminal(found->first);value&&value->name.empty()&&(value->bit==0||value->bit==1||value->bit==2))continue;
            if(found->second.booleanInputs&&!found->second.booleanInputs->parity&&!opaqueConstantSources_.contains(found->first.name)) {
                const auto& input=*found->second.booleanInputs;
                const auto state=input.dominantOne?1:0;
                if(std::any_of(input.bits.begin(),input.bits.end(),
                    [this,state](const Bit& bit){return definiteValue(bit,state);}))continue;
                if(const auto terminal=neutralBoolean(input)) {
                    pending.push_back(*terminal);continue;
                }
            }
            if(found->second.logic)return found->second.source;
            if(found->second.alias)pending.push_back(*found->second.alias);
            // Explicit worklist avoids recursive-stack limits on inversion
            // chains and checks another known input after an opaque branch.
            if(found->second.inverterInputs)
                for(auto at=found->second.inverterInputs->rbegin();at!=found->second.inverterInputs->rend();++at)
                    pending.push_back(*at);
        }
        return {};
    }
};
}
