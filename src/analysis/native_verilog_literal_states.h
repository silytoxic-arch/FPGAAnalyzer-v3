#pragma once
#include <charconv>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

namespace fpga::analysis::detail {
// Recovered literal constructor states, before unproved expression folding.
// 1 => encoded X(2), 2 => encoded Z(3). Sa(4), including '?' and casex X/Z,
// is deliberately distinct. Unsupported/malformed forms remain unknown.
inline std::optional<unsigned> nativeVerilogLiteralStates(std::string_view input,char caseMode=0) {
    std::string text;
    for(char c:input)if(c!='_')text+=c>='A'&&c<='Z'?static_cast<char>(c-'A'+'a'):c;
    const auto quote=text.find('\'');
    if(quote==std::string::npos)return 0;
    std::optional<std::uint64_t> width;
    if(quote!=0) {
        std::uint64_t parsed{};
        const auto [end,error]=std::from_chars(text.data(),text.data()+quote,parsed);
        if(error!=std::errc{}||end!=text.data()+quote||parsed>std::numeric_limits<std::int32_t>::max())
            return std::nullopt;
        width=parsed;
    }
    auto payload=quote+1;
    const auto state=[&](char c)->unsigned {
        if(c=='x')return caseMode=='x'?0U:1U;
        if(c=='z')return caseMode=='x'||caseMode=='z'?0U:2U;
        return 0;
    };
    if(!width&&payload+1==text.size()&&
       (text[payload]=='x'||text[payload]=='z'||text[payload]=='0'||text[payload]=='1'))
        return state(text[payload]);
    if(payload<text.size()&&text[payload]=='s')++payload;
    if(payload>=text.size())return std::nullopt;
    const char base=text[payload++];
    if(payload==text.size())return std::nullopt;
    unsigned step{};
    if(base=='b')step=1;else if(base=='o')step=3;else if(base=='h')step=4;
    else if(base=='d') {
        if(payload+1==text.size()&&(text[payload]=='x'||text[payload]=='z'||text[payload]=='?'))
            return width&&*width==0?0U:state(text[payload]);
        for(auto at=payload;at<text.size();++at)if(text[at]<'0'||text[at]>'9')return std::nullopt;
        return 0;
    } else return std::nullopt;
    unsigned result=0;
    std::uint64_t lowBit=0;
    for(auto at=text.size();at>payload;) {
        const char digit=text[--at];
        if(digit!='x'&&digit!='z'&&digit!='?') {
            const int value=digit>='0'&&digit<='9'?digit-'0':digit>='a'&&digit<='f'?digit-'a'+10:-1;
            if(value<0||value>=(1<<step))return std::nullopt;
        }
        if(!width||lowBit<*width)result|=state(digit);
        lowBit+=step;
    }
    return result;
}
}
