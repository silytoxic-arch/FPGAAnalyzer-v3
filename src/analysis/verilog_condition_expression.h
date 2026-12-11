#pragma once
#include "parser/design_parser.h"
#include <algorithm>
#include <functional>
#include <optional>
#include <regex>
#include <string_view>
#include <utility>

namespace fpga::analysis::detail {
// Bounded expression-tree width adapter for the native flag-zero condition
// helper. Input operators are normalized (as supplied by standardTokens).
// The parser must consume the entire range; unsupported constructs
// retain an unknown width. This is not HDL elaboration or type resolution.
class VerilogConditionExpression {
public:
    using Width = std::optional<std::size_t>;
    using Resolver = std::function<Width(std::size_t,std::size_t)>;
    VerilogConditionExpression(const std::vector<parser::HdlToken>& tokens,
        std::size_t begin,std::size_t end,Resolver leaf,Resolver count)
        : tokens_(tokens),at_(begin),end_(std::min(end,tokens.size())),
          leaf_(std::move(leaf)),count_(std::move(count)) {}
    [[nodiscard]] Width width() {
        const auto value=expression(0,0);
        return value.valid && at_==end_ ? value.width : Width{};
    }
    // Syntax admission is independent of leaf width resolution. A scalar AST
    // root can have unknown-width children; consume the entire range first.
    [[nodiscard]] bool scalarResult() {
        const auto value=expression(0,0);
        return value.valid && at_==end_ && value.scalarRoot;
    }
private:
    struct Value { bool valid{};Width width; bool scalarRoot{}; };
    const std::vector<parser::HdlToken>& tokens_;
    std::size_t at_,end_;
    Resolver leaf_,count_;
    bool is(std::string_view s) const {return at_<end_&&tokens_[at_].text==s;}
    bool take(std::string_view s) {if(!is(s))return false;++at_;return true;}
    // Native grammar table replay corroborates unary > power > arithmetic >
    // relation > equality > bitwise > logical; power is left associative.
    static int precedence(std::string_view op) {
        if(op=="?")return 1;
        if(op=="||")return 2;
        if(op=="&&")return 3;
        if(op=="|")return 4;
        if(op=="^"||op=="^~"||op=="~^")return 5;
        if(op=="&")return 6;
        if(op=="=="||op=="!="||op=="==="||op=="!==")return 7;
        if(op=="<"||op=="<="||op==">"||op==">=")return 8;
        if(op=="<<"||op==">>"||op=="<<<"||op==">>>")return 9;
        if(op=="+"||op=="-")return 10;
        if(op=="*"||op=="/"||op=="%")return 11;
        if(op=="**")return 12;
        return -1;
    }
    Value expression(int minimum,unsigned depth) {
        if(depth>128)return {};
        auto left=primary(depth+1);
        if(!left.valid)return {};
        while(at_<end_) {
            const auto op=tokens_[at_].text;
            const auto rank=precedence(op);
            if(rank<minimum)break;
            ++at_;
            if(op=="?") {
                const auto yes=expression(0,depth+1);
                if(!yes.valid||!take(":"))return {};
                const auto no=expression(rank,depth+1);
                if(!no.valid)return {};
                // Full native ternary-result width semantics remain unproved.
                left.width.reset();
                left.scalarRoot=false;
                continue;
            }
            const auto right=expression(rank+1,depth+1);
            if(!right.valid)return {};
            left.scalarRoot=rank==2||rank==3||rank==7||rank==8;
            if(left.scalarRoot)left.width=1;
            else if(rank==9)left.width.reset(); // shift width helper not admitted
            else if(left.width&&right.width) {
                if(op!="**")left.width=std::max(*left.width,*right.width);
            } else left.width.reset();
        }
        return left;
    }
    Value primary(unsigned depth) {
        if(at_>=end_||depth>128)return {};
        const auto start=at_;
        const auto op=tokens_[at_].text;
        if(op=="!"||op=="~"||op=="+"||op=="-"||op=="&"||op=="|"||
           op=="^"||op=="~&"||op=="~|"||op=="~^"||op=="^~") {
            ++at_;
            auto child=expression(13,depth+1);
            if(!child.valid)return {};
            child.scalarRoot=op!="~"&&op!="+"&&op!="-";
            if(op=="!")child.width=1;
            else if(op!="~"&&op!="+"&&op!="-")child.width.reset();
            return child;
        }
        if(take("(")) {
            auto value=expression(0,depth+1);
            if(!value.valid||!take(")"))return {};
            return value;
        }
        if(take("{")) {
            const auto countBegin=at_;
            auto first=expression(0,depth+1);
            if(!first.valid)return {};
            if(is("{")) {
                const auto repetitions=count_(countBegin,at_);
                const auto repeated=primary(depth+1);
                if(!repeated.valid||!take("}"))return {};
                Width width;
                if(repetitions&&*repetitions>0&&repeated.width&&*repeated.width>0&&
                   *repetitions<=65536 / *repeated.width)width=*repetitions * *repeated.width;
                return {true,width};
            }
            Width total=first.width;
            while(take(",")) {
                const auto item=expression(0,depth+1);
                if(!item.valid)return {};
                if(total&&item.width&&*item.width<=65536&&*total<=65536-*item.width)*total+=*item.width;
                else total.reset();
            }
            if(!take("}"))return {};
            return {true,total};
        }
        if(tokens_[at_].kind!=parser::HdlTokenKind::Identifier&&
           tokens_[at_].kind!=parser::HdlTokenKind::Number)return {};
        if(tokens_[at_].kind==parser::HdlTokenKind::Number) {
            // Zero-allocation Verilog numeric literal validator (replaces std::regex_match in hot loop).
            const std::string_view s = tokens_[at_].text;
            const auto isDecDigit = [](char c) noexcept { return c >= '0' && c <= '9'; };
            const auto isBasedDigit = [](char base, char c) noexcept {
                if (c == '_' || c == 'x' || c == 'X' || c == 'z' || c == 'Z' || c == '?') return true;
                switch (base) {
                case 'b': case 'B': return c == '0' || c == '1';
                case 'o': case 'O': return c >= '0' && c <= '7';
                case 'd': case 'D': return c >= '0' && c <= '9';
                case 'h': case 'H': return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
                default: return false;
                }
            };
            const auto validNumeric = [&]() noexcept -> bool {
                if (s.empty()) return false;
                const auto quote = s.find('\'');
                if (quote != std::string_view::npos) {
                    if (quote > 0) {
                        if (!isDecDigit(s[0])) return false;
                        for (std::size_t i = 1; i < quote; ++i)
                            if (!isDecDigit(s[i]) && s[i] != '_') return false;
                    }
                    std::size_t p = quote + 1;
                    if (p >= s.size()) return false;
                    // SV unsized tick literal: '0, '1, 'x, 'X, 'z, 'Z
                    if (quote == 0 && s.size() == 2 &&
                        (s[1] == '0' || s[1] == '1' || s[1] == 'x' || s[1] == 'X' || s[1] == 'z' || s[1] == 'Z'))
                        return true;
                    if (s[p] == 's' || s[p] == 'S') ++p;
                    if (p >= s.size()) return false;
                    const char base = s[p++];
                    if (base != 'b' && base != 'B' && base != 'o' && base != 'O' &&
                        base != 'd' && base != 'D' && base != 'h' && base != 'H') return false;
                    if (p >= s.size()) return false;
                    for (; p < s.size(); ++p)
                        if (!isBasedDigit(base, s[p])) return false;
                    return true;
                }
                if (!isDecDigit(s[0])) return false;
                std::size_t p = 1;
                while (p < s.size() && (isDecDigit(s[p]) || s[p] == '_')) ++p;
                if (p < s.size() && s[p] == '.') {
                    ++p;
                    if (p >= s.size() || !isDecDigit(s[p])) return false;
                    while (p < s.size() && (isDecDigit(s[p]) || s[p] == '_')) ++p;
                }
                if (p < s.size() && (s[p] == 'e' || s[p] == 'E')) {
                    ++p;
                    if (p < s.size() && (s[p] == '+' || s[p] == '-')) ++p;
                    if (p >= s.size() || !isDecDigit(s[p])) return false;
                    while (p < s.size() && (isDecDigit(s[p]) || s[p] == '_')) ++p;
                }
                return p == s.size();
            };
            if (!validNumeric()) return {};
        }
        const bool acceptsPostfix=tokens_[at_].kind==parser::HdlTokenKind::Identifier;
        ++at_;
        bool unsupported=false;
        for(;acceptsPostfix;) {
            if(take("(")) {
                unsupported=true;
                if(!take(")")) {
                    do {if(!expression(0,depth+1).valid)return {};}while(take(","));
                    if(!take(")"))return {};
                }
            } else if(take("[")) {
                if(!expression(0,depth+1).valid)return {};
                if(take(":")||take("+:")||take("-:"))
                    if(!expression(0,depth+1).valid)return {};
                if(!take("]"))return {};
            } else if(take(".")||take("::")) {
                unsupported=true;
                if(at_>=end_||tokens_[at_].kind!=parser::HdlTokenKind::Identifier)return {};
                ++at_;
            } else break;
        }
        return {true,unsupported?Width{}:leaf_(start,at_)};
    }
};
} // namespace fpga::analysis::detail
