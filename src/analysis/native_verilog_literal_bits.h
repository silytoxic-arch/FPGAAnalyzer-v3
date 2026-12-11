#pragma once

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fpga::analysis::detail {
struct NativeVerilogLiteralBits {
    std::vector<std::uint8_t> bits; // low position first: S0=0 S1=1 Sx=2 Sz=3 Sa=4
    bool signedValue{};
    bool unbasedFill{}; // one-bit constructor; context fill is a separate operation
};

// Bounded counterpart of 1800d1350 -> 1800d1e40 -> 1800d2860.
// Decodes a literal's own width, not arbitrary expression/assignment sizing.
inline std::optional<NativeVerilogLiteralBits> nativeVerilogLiteralBits(
    std::string_view input,char caseMode=0) {
    constexpr std::size_t limit=4096;
    if(input.empty()||input.size()>16384)return {};
    std::string text;
    for(char c:input) {
        if(c=='_'||c==' '||c=='\t'||c=='\r'||c=='\n')continue;
        text+=c>='A'&&c<='Z'&&c!='S'?static_cast<char>(c-'A'+'a'):c;
    }
    if(text.empty())return {};
    const auto state=[&](char c)->std::optional<std::uint8_t> {
        if(c=='x')return caseMode=='x'?4:2;
        if(c=='z')return caseMode=='x'||caseMode=='z'?4:3;
        if(c=='?')return 4;
        return {};
    };
    NativeVerilogLiteralBits result;
    const auto quote=text.find('\'');
    std::optional<std::size_t> width;
    auto at=std::size_t{0};unsigned base=10;
    if(quote!=std::string::npos) {
        if(quote) {
            std::size_t value{};
            const auto [last,error]=std::from_chars(text.data(),text.data()+quote,value);
            if(error!=std::errc{}||last!=text.data()+quote||value==0||value>limit)return {};
            width=value;
        }
        at=quote+1;
        if(!width&&at+1==text.size()) {
            const char c=text[at];
            if(c!='0'&&c!='1'&&c!='x'&&c!='z')return {};
            result.bits.push_back(c=='0'?0:c=='1'?1:*state(c));
            result.unbasedFill=true;
            return result;
        }
        if(at<text.size()&&text[at]=='s'){result.signedValue=true;++at;}
        if(at==text.size())return {};
        const auto radix=text[at++];
        if(radix=='b')base=2;else if(radix=='o')base=8;
        else if(radix=='h')base=16;else if(radix!='d')return {};
    } else result.signedValue=true;
    if(at==text.size())return {};
    const auto payload=std::string_view(text).substr(at);
    if(base==10) {
        if(quote!=std::string::npos&&payload.size()==1&&state(payload.front()))result.bits.push_back(*state(payload.front()));
        else {
            result.bits.push_back(0);
            for(char c:payload) {
                if(c<'0'||c>'9')return {};
                unsigned carry=static_cast<unsigned>(c-'0');
                for(auto& bit:result.bits) {
                    const auto value=static_cast<unsigned>(bit)*10+carry;
                    bit=static_cast<std::uint8_t>(value&1U);carry=value>>1;
                }
                while(carry) {
                    if(result.bits.size()==width.value_or(limit)) {
                        if(!width)return {};
                        break; // explicit width discards high numeric bits
                    }
                    result.bits.push_back(static_cast<std::uint8_t>(carry&1U));carry>>=1;
                }
            }
            while(result.bits.size()>1&&result.bits.back()==0)result.bits.pop_back();
        }
    } else {
        const unsigned step=base==2?1:base==8?3:4;
        for(auto i=payload.size();i>0;) {
            const char c=payload[--i];const auto unknown=state(c);
            const int value=c>='0'&&c<='9'?c-'0':c>='a'&&c<='f'?c-'a'+10:-1;
            if(!unknown&&(value<0||value>=static_cast<int>(base)))return {};
            for(unsigned bit=0;bit<step;++bit) {
                if(result.bits.size()<width.value_or(limit))
                    result.bits.push_back(unknown?*unknown:static_cast<std::uint8_t>((value>>bit)&1));
                else if(!width)return {};
            }
        }
    }
    const auto extension=result.bits.empty()||result.bits.back()<2?0:result.bits.back();
    result.bits.resize(width.value_or(std::max<std::size_t>(32,result.bits.size())),static_cast<std::uint8_t>(extension));
    // The native converter adds a zero sign bit to positive unsized signed
    // values whose constructed most significant bit would otherwise be one.
    if(!width&&result.signedValue&&!result.bits.empty()&&result.bits.back()==1) {
        if(result.bits.size()==limit)return {};
        result.bits.push_back(0);
    }
    return result;
}
}
