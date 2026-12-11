#pragma once
#include "parser/design_parser.h"
#include <functional>
#include <set>
#include <utility>

namespace fpga::analysis::detail {
// Bounded default-frontend adapter for the +0x210 constructor line, not
// location.first_line. Native cloneInto preserves a declaration template's
// constructor line; assign_expr is constructed after reading its delimiter.
class VerilogHierarchyLines {
public:
    using Tokens=std::vector<parser::HdlToken>;
    VerilogHierarchyLines(const core::SourceFile& source,const Tokens& tokens,
        std::size_t begin,std::size_t end,std::function<std::size_t(std::size_t)> line)
        :continuous(tokens.size(),false),source_(source),t_(tokens),end_(end),line_(std::move(line)) {
        collect(begin);
        for(auto i=begin;i<end_;++i)if(word(i,"assign")) {
            auto stop=delimiter(i+1,end_,false);
            if(stop==end_)continue;
            for(auto j=i;j<=stop;++j)continuous[j]=true;
            inspectAssignments(i+1,stop,false,false);
            i=stop;
        }
        for(const auto& init:initializers_)
            inspectAssignments(init.first,init.second,true,registerInitializers_.contains(init.first));
    }
    bool hasLogic{};
    std::vector<bool> continuous;
private:
    const core::SourceFile& source_;
    const Tokens& t_;
    std::size_t end_;
    std::function<std::size_t(std::size_t)> line_;
    std::set<std::size_t> wireLines_,registerInitializers_;
    std::vector<std::pair<std::size_t,std::size_t>> initializers_;
    bool word(std::size_t i,std::string_view value)const {
        return i<end_&&t_[i].text==value&&t_[i].offset<source_.content().size()&&
            source_.content()[t_[i].offset]!='\\';
    }
    static bool type(std::string_view s) {
        return s=="wire"||s=="reg"||s=="logic"||s=="input"||s=="output"||s=="inout"||
            s=="tri"||s=="tri0"||s=="tri1"||s=="triand"||s=="trior"||s=="trireg"||
            s=="wand"||s=="wor"||s=="uwire"||s=="integer"||s=="int"||s=="time"||
            s=="real"||s=="realtime"||s=="bit"||s=="byte"||s=="shortint"||s=="longint"||
            s=="supply0"||s=="supply1";
    }
    static bool qualifier(std::string_view s) {
        return type(s)||s=="signed"||s=="unsigned"||s=="var"||s=="const";
    }
    std::size_t matching(std::size_t at,std::string_view open,std::string_view close)const {
        int depth=0;
        for(auto i=at;i<end_;++i) {
            if(t_[i].text==open)++depth;
            else if(t_[i].text==close&&--depth==0)return i;
        }
        return end_;
    }
    std::size_t delimiter(std::size_t start,std::size_t limit,bool comma)const {
        int round=0,square=0,brace=0;
        for(auto i=start;i<limit;++i) {
            const auto& s=t_[i].text;
            if(round==0&&square==0&&brace==0&&(s==";"||(comma&&s==",")||s==")"))return i;
            if(s=="(")++round;else if(s==")")--round;
            else if(s=="[")++square;else if(s=="]")--square;
            else if(s=="{")++brace;else if(s=="}")--brace;
        }
        return limit;
    }
    void collect(std::size_t begin) {
        int block=0,generate=0,round=0;
        const auto headerEnd=delimiter(begin,end_,false);
        std::string subprogram;
        for(auto i=begin;i<end_;++i) {
            if(word(i,"function")||word(i,"task")||word(i,"class")) {
                subprogram=word(i,"function")?"endfunction":word(i,"task")?"endtask":"endclass";
            }
            if(!subprogram.empty()) {if(word(i,subprogram))subprogram.clear();continue;}
            if(word(i,"begin")||word(i,"fork"))++block;
            else if((word(i,"end")||word(i,"join")||word(i,"join_any")||word(i,"join_none"))&&block>0)--block;
            if(word(i,"generate"))++generate;
            else if(word(i,"endgenerate")&&generate>0)--generate;
            // Parameter types do not produce AST_WIRE; #(...) is skipped whole.
            if(t_[i].text=="#"&&i+1<end_&&t_[i+1].text=="(") {
                i=matching(i+1,"(",")");if(i==end_)break;continue;
            }
            if(word(i,"parameter")||word(i,"localparam")||word(i,"typedef")) {
                i=delimiter(i+1,end_,false);if(i==end_)break;continue;
            }
            if(t_[i].text=="(")++round;else if(t_[i].text==")"&&round>0)--round;
            if(block||generate||!type(t_[i].text)||!word(i,t_[i].text))continue;
            // At most one header-parenthesis level is a direct module port.
            if(round>1||(round>0&&i>headerEnd))continue;
            const auto templateLine=line_(t_[i].line);
            bool reg=false,logical=false,net=false,input=word(i,"input");
            auto start=i;
            while(start<end_&&qualifier(t_[start].text)&&word(start,t_[start].text)) {
                reg=reg||word(start,"reg");
                logical=logical||word(start,"logic")||word(start,"bit")||word(start,"var")||
                    word(start,"integer")||word(start,"int")||word(start,"byte")||
                    word(start,"shortint")||word(start,"longint");
                net=net||word(start,"wire")||word(start,"tri")||word(start,"wand")||
                    word(start,"wor")||word(start,"uwire")||word(start,"tri0")||word(start,"tri1");
                ++start;
            }
            reg=reg||(logical&&!net);
            while(start<end_&&t_[start].text=="[") {start=matching(start,"[","]");if(start==end_)break;++start;}
            for(;;) {
                const auto stop=delimiter(start,end_,true);
                if(start>=stop||stop==end_)break;
                const bool name=t_[start].kind==parser::HdlTokenKind::Identifier;
                // Unpacked dimensions lower to MEMORY, not direct WIRE.
                const bool memory=start+1<stop&&t_[start+1].text=="[";
                if(name&&!memory) {
                    wireLines_.insert(templateLine);
                    if(!input&&start+1<stop&&t_[start+1].text=="=") {
                        initializers_.emplace_back(start,stop);
                        if(reg)registerInitializers_.insert(start);
                    }
                }
                i=stop;
                if(t_[stop].text==")"&&round>0)--round;
                if(t_[stop].text!=","||stop+1>=end_||type(t_[stop+1].text))break;
                start=stop+1;
            }
        }
    }
    void inspectAssignments(std::size_t start,std::size_t stop,bool initializer,bool reg) {
        for(auto part=start;part<stop;) {
            const auto end=delimiter(part,stop,true);
            // Explicit identifier/select lvalues retain AST_IDENTIFIER. Other
            // admitted lvalue roots, e.g. concatenations, cannot use this gate.
            bool identifier=part<end&&t_[part].kind==parser::HdlTokenKind::Identifier;
            auto lhs=part+1;
            while(identifier&&lhs<end&&t_[lhs].text=="[") {
                const auto close=matching(lhs,"[","]");
                if(close>=end){identifier=false;break;}lhs=close+1;
            }
            identifier=identifier&&lhs<end&&t_[lhs].text=="=";
            if(reg||!identifier||!wireLines_.contains(line_(t_[end].line)))hasLogic=true;
            if(initializer||end==stop)break;
            part=end+1;
        }
    }
};
}
