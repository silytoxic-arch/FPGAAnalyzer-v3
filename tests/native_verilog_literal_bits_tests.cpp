#include "analysis/native_verilog_literal_bits.h"
#include <iostream>
#include <string>
#include <vector>

using fpga::analysis::detail::nativeVerilogLiteralBits;
int main() {
    int checks=0, failures=0;
    const auto check=[&](bool ok,const std::string& label){++checks;if(!ok){++failures;std::cerr<<"FAIL "<<label<<'\n';}};
    struct Case {const char* literal;const char* msb;bool sign{};bool fill{};char mode{};};
    for(const auto& c:std::vector<Case>{
        {"4'b1010","1010"},{"8'hA5","10100101"},{"6'o72","111010"},
        {"8'd255","11111111"},{"4'd255","1111"},{"4'd256","0000"},
        {"4'd257","0001"},{"8'd65537","00000001"},{"1'b10","0"},
        {"1'b11","1"},{"8'shF","00001111",true},{"1'sb1","1",true},
        {"8'hx","22222222"},{"8'hz","33333333"},{"8'h?","44444444"},
        {"4'hx0","0000"},{"4'h0x","2222"},{"8'h1x","00012222"},
        {"8'hx1","22220001"},{"8'dX","22222222"},{"8'dZ","33333333"},
        {"8'd?","44444444"},{"4'HZ","3333"},{"4'HX","2222"},
        {"8'bx01","22222201"},{"8'bz01","33333301"},{"8'b?01","44444401"},
        {"4'bxz?1","2341"},{"4'bxz?1","4441",false,false,'x'},
        {"4'bxz?1","2441",false,false,'z'},
        {"'0","0",false,true},{"'1","1",false,true},{"'X","2",false,true},
        {"'Z","3",false,true},{"'x","4",false,true,'x'},
        {"'z","4",false,true,'z'},{"4 ' b 10_01","1001"},
        {"32'd4294967295","11111111111111111111111111111111"},
        {"32'd4294967296","00000000000000000000000000000000"},
        {"4294967295","011111111111111111111111111111111",true},
        {"'shffffffff","011111111111111111111111111111111",true},
        {"'hffffffff","11111111111111111111111111111111"},
        {"'h000000001","000000000000000000000000000000000001"},
        {"0","00000000000000000000000000000000",true},
        {"'d1","00000000000000000000000000000001"}}) {
        const auto value=nativeVerilogLiteralBits(c.literal,c.mode);
        check(value.has_value(),std::string(c.literal)+" admitted");
        if(!value)continue;
        std::string msb;for(auto i=value->bits.rbegin();i!=value->bits.rend();++i)msb+=char('0'+*i);
        check(msb==c.msb,std::string(c.literal)+" literal width and states: "+msb);
        check(value->signedValue==c.sign&&value->unbasedFill==c.fill,std::string(c.literal)+" constructor flags");
    }
    for(const auto* bad:{"","x","z","?","-1","+1","1.0","8'b2","8'o8","8'hg","8'd1x",
            "'","'s","'b","'q1","'2","'?","8'Sb1","0'b1","4097'b1","999999999999999999999'b1","8'h1junk"})
        check(!nativeVerilogLiteralBits(bad),std::string(bad)+" remains unsupported/invalid");
    const auto wide=nativeVerilogLiteralBits("4096'h1");
    check(wide&&wide->bits.size()==4096&&wide->bits.front()==1&&wide->bits.back()==0,"bounded wide literal retains bit vector");
    check(!nativeVerilogLiteralBits(std::string(16385,'1')),"oversize text returns unknown");
    // Independent arithmetic expectations, rather than replaying the decoder.
    for(unsigned n=0;n<512;++n)for(unsigned width=1;width<=12;++width) {
        const auto value=nativeVerilogLiteralBits(std::to_string(width)+"'d"+std::to_string(n));
        unsigned actual=0;if(value)for(unsigned i=0;i<value->bits.size();++i)actual|=unsigned(value->bits[i])<<i;
        check(value&&value->bits.size()==width&&actual==(n&((1U<<width)-1)),"decimal truncation matrix");
    }
    std::cout<<checks<<" checks, "<<failures<<" failures\n";
    return failures?1:0;
}
